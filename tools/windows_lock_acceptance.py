#!/usr/bin/env python3
r"""Acceptance run for moLink's idle lock on the Windows VM.

The host-side script drives the guest only through VNC (vncdotool) and the
shared folder (`/home/zwy/vms/share` <-> `\\\\host.lan\\Data`). It writes one
PowerShell script into the share, starts it through the Windows Run dialog, and
waits for that script's result files.

The guest script:

  * reads the current idle-lock timeout and the loopback bearer token from the
    core's loopback API,
  * sets the timeout to `--seconds` (default 60) through
    `POST /api/lock-timeout`, the same setting and file the Preferences
    dropdown writes,
  * sends one request to the core through the guest's own LAN address. That
    is a non-loopback peer, which is what arms the idle timer (`note_remote`);
    the local shell is exempt from the lock and cannot arm it,
  * polls `/api/state` through the same LAN address until `locked` is true
    (that route is allowed while locked and does not reset the idle timer),
  * runs `sc query moLinkSession`, and
  * restores the original timeout in a `finally` block, so an interrupted or
    failing run still puts the setting back.

The timeout must be changed in the guest: the guest's LAN address is behind
user-mode networking and unreachable from this machine, while `vncdotool`'s
`type` cannot press Shift, so quoted commands are not typed. A `.ps1` in the
share is started by opening `cmd` through Run and typing one quote-free line
at the console prompt:

    powershell -nop -ep bypass -f \\host.lan\Data\<file>

Typing a path with backslashes into the Run dialog itself does not work on
this guest (the dialog's autocomplete truncates the typed line).

The share directory is cached by the guest for up to a few minutes, so the
launch is retried until the script's start marker appears.

Output on success:

    lock_triggered=True
    sc_state=STATE              : 4  RUNNING
    screenshot=/tmp/windows_lock.png
    restored_lock_timeout=600

Exit codes: 0 lock observed, 1 run completed but the host did not lock
(a real finding, see docs/w3.md), 2 the run could not be completed.

Usage:
    python3 tools/windows_lock_acceptance.py --dry-run
    python3 tools/windows_lock_acceptance.py
"""

from __future__ import annotations

import argparse
import os
import re
import shlex
import socket
import subprocess
import sys
import time

DEFAULT_GUEST_PORT = 28418
DEFAULT_RUN_FIELD = (240, 633)


def focus_run_field(vnc, field: tuple[int, int] | None) -> None:
    """Click the Run dialog's Open field before typing into it.

    The dialog does not always hold keyboard focus when it opens, and keys
    typed before that are dropped. `--run-field X Y` exists for guests whose
    dialog sits elsewhere; `--run-field none` skips the click when the field
    already has focus.
    """
    if field is None:
        return
    x, y = field
    vnc.run("move", str(x), str(y), "click", "1")
    time.sleep(0.5)


def parse_server(text: str) -> tuple[str, int]:
    """`host::port` (vncdo spelling) or `host:port` -> (host, port)."""
    if "::" in text:
        host, _, port = text.partition("::")
        return host or "127.0.0.1", int(port or 5900)
    host, sep, port = text.rpartition(":")
    if not sep:
        return text, 5900
    return host, int(port)


def vnc_probe(server: str, timeout: float = 3.0) -> None:
    host, port = parse_server(server)
    with socket.create_connection((host, port), timeout=timeout):
        pass


class Vnc:
    """One vncdo invocation per action; quoting is the caller's job."""

    def __init__(self, vncdo: str, server: str,
                 run_field: tuple[int, int] | None = DEFAULT_RUN_FIELD,
                 timeout: float = 120.0) -> None:
        self.vncdo = vncdo
        self.server = server
        self.run_field = run_field
        self.timeout = timeout

    def run(self, *actions: str) -> None:
        command = [self.vncdo, "-s", self.server, *actions]
        result = subprocess.run(
            command, capture_output=True, text=True, timeout=self.timeout
        )
        if result.returncode != 0:
            raise RuntimeError(
                f"vncdo {' '.join(shlex.quote(a) for a in actions)} failed "
                f"({result.returncode}): {result.stderr.strip()}"
            )

    def open_console(self, command_line: str) -> None:
        # Open `cmd` through Run, then type the real command at the console
        # prompt. Typing a path-with-backslashes into the Run dialog itself is
        # unreliable: the dialog autocompletes and the typed line arrives
        # truncated, so the guest never runs it (seen on the win10 guest).
        # `cmd` is short and lowercase, so it survives `type`.
        # Escape first: with a full-screen app in front, Win+R opens behind it
        # and the keystrokes land in the app instead of the dialog.
        self.run("key", "esc")
        time.sleep(0.5)
        self.run("key", "super-r")
        time.sleep(2.5)
        focus_run_field(self, self.run_field)
        self.run("key", "home", "key", "shift-end", "key", "del")
        time.sleep(0.5)
        self.run("--delay", "100", "type", "cmd")
        time.sleep(1.0)
        self.run("key", "enter")
        time.sleep(4.0)
        # The guest caches the share's directory listing and drops a stale
        # connection: a freshly written file can answer "path does not exist"
        # for minutes. One `dir` of the share root re-establishes the
        # connection and refreshes the cache before the real command runs.
        self.run("--delay", "100", "type", "dir \\\\host.lan\\Data")
        time.sleep(0.5)
        self.run("key", "enter")
        time.sleep(3.0)
        # Typing the whole line in one go loses characters on this guest, so
        # send it in short chunks with a pause between them. The command is
        # lowercase on purpose: `type` does not press Shift.
        for start in range(0, len(command_line), 12):
            chunk = command_line[start:start + 12]
            self.run("--delay", "120", "type", chunk)
            time.sleep(0.35)
        time.sleep(0.5)
        self.run("key", "enter")

    def capture(self, path: str) -> None:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        self.run("capture", path)


GUEST_SCRIPT = r"""$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$outFile = '\\host.lan\Data\__PREFIX___out.txt'
$scFile = '\\host.lan\Data\__PREFIX___sc.txt'
$startFile = '\\host.lan\Data\__PREFIX___start.txt'
$port = __GUEST_PORT__
$seconds = __SECONDS__
$maxWait = __WAIT__
$lines = New-Object System.Collections.Generic.List[string]
$orig = -1
$locked = $false
$elapsed = 0
$unlockedBefore = $false
# The one file that tells the host this instance really started. Written before
# any slow work so a retried launch does not start a second copy.
Set-Content -Path $startFile -Value (Get-Date -Format o) -Encoding ascii
$loop = "http://127.0.0.1:$port"
try {
  $state = (& curl.exe -s -m 8 "$loop/api/state") | ConvertFrom-Json
  if ($state.port -and [int]$state.port -ne $port) {
    $port = [int]$state.port
    $loop = "http://127.0.0.1:$port"
  }
  $orig = [int]$state.lock_timeout
  $dev = (& curl.exe -s -m 8 "$loop/api/device") | ConvertFrom-Json
  $token = $dev.token
  $lines.Add("original_lock_timeout=$orig")

  $ips = @(Get-NetIPAddress -AddressFamily IPv4 |
    Where-Object { $_.IPAddress -notlike '127.*' -and $_.IPAddress -notlike '169.254.*' } |
    ForEach-Object { $_.IPAddress })
  $ip = ''
  foreach ($candidate in $ips) {
    $code = & curl.exe -s -m 6 -o NUL -w "%{http_code}" "http://${candidate}:$port/api/state"
    if ($code -eq '200') { $ip = $candidate; break }
  }
  if ($ip -eq '') { throw 'no non-loopback address answered the core' }
  $remote = "http://${ip}:$port"
  $lines.Add("guest_ip=$ip")

  # Loopback never reports the lock (the local UI is exempt), so the remote
  # state is the only witness. A host left locked by an earlier run would make
  # lock_triggered meaningless; /api/login accepts the verification code
  # while locked and clears it.
  $first = (& curl.exe -s -m 8 "$remote/api/state") | ConvertFrom-Json
  if ($first.locked) {
    $code = $dev.code.value
    $re = & curl.exe -s -m 8 -o NUL -w "%{http_code}" -X POST `
        -H "Authorization: Bearer $code" "$remote/api/login"
    # The body carries a session token; log only the status.
    $lines.Add("pre_unlock=http_$re")
    $first = (& curl.exe -s -m 8 "$remote/api/state") | ConvertFrom-Json
  }

  # Same setting and file as the Preferences dropdown. Setting it resets the
  # idle timer, so do it before the request that arms the timer.
  $set = (& curl.exe -s -m 8 -X POST -H "Authorization: Bearer $token" `
      "$loop/api/lock-timeout?seconds=$seconds") | ConvertFrom-Json
  $lines.Add("set_lock_timeout=$($set.lock_timeout)")

  # The host must start unlocked: one that was already locked proves nothing
  # about this timeout.
  $unlockedBefore = -not $first.locked
  $lines.Add("remote_unlocked_before=$($unlockedBefore.ToString().ToLower())")

  # A request from the guest's LAN address is a non-loopback peer for the
  # core: this is what lets the idle lock exist at all. The request does not
  # count as activity, so it starts the timer instead of postponing it.
  $arm = & curl.exe -s -m 8 -o NUL -w "%{http_code}" "$remote/api/state"
  $lines.Add("armed_remote_request=http_$arm")

  $t0 = Get-Date
  while ($unlockedBefore -and $elapsed -lt $maxWait) {
    Start-Sleep -Seconds 2
    $elapsed = [int]((Get-Date) - $t0).TotalSeconds
    $body = & curl.exe -s -m 8 "$remote/api/state"
    if ($body) {
      $j = $body | ConvertFrom-Json
      if ($j.locked) { $locked = $true; break }
    }
  }
  $lines.Add("lock_triggered=$($locked.ToString().ToLower())")
  $lines.Add("elapsed_seconds=$elapsed")

  # While locked, remote API traffic other than /api/state and /api/login is
  # refused with 423: that is the user-visible half of the lock.
  if ($locked) {
    $probe = & curl.exe -s -m 8 -o NUL -w "%{http_code}" "$remote/api/settings"
    $lines.Add("locked_remote_settings_status=http_$probe")
  }
} catch {
  $lines.Add("error=$($_.Exception.Message)")
} finally {
  if ($orig -ge 0) {
    try {
      $dev2 = (& curl.exe -s -m 8 "$loop/api/device") | ConvertFrom-Json
      $back = (& curl.exe -s -m 8 -X POST `
          -H "Authorization: Bearer $($dev2.token)" `
          "$loop/api/lock-timeout?seconds=$orig") | ConvertFrom-Json
      $lines.Add("restored_lock_timeout=$($back.lock_timeout)")
    } catch {
      $lines.Add("restore_error=$($_.Exception.Message)")
    }
  } else {
    $lines.Add("restore_skipped=original timeout unknown")
  }
  # A host left locked after the run keeps every remote browser out until a
  # code is entered, so put it back the way it was. The long-term code does
  # not spend a single-use use; the loopback /api/settings route exposes it
  # only to this machine. Only the HTTP status is logged, never the token.
  if (-not $unlockedBefore -or ($locked)) {
    try {
      $cfg = (& curl.exe -s -m 8 -H "Authorization: Bearer $token" `
          "$loop/api/settings") | ConvertFrom-Json
      if ($cfg.long_term_code) {
        $code = & curl.exe -s -m 8 -o NUL -w "%{http_code}" -X POST `
            -H "Authorization: Bearer $($cfg.long_term_code)" "$remote/api/login"
        $lines.Add("unlock_after=http_$code")
      }
    } catch {
      $lines.Add("unlock_after_error=$($_.Exception.Message)")
    }
  }
  & sc.exe query moLinkSession | Out-File -Encoding ascii $scFile
  $lines.Add("state_line=" + (Select-String -Path $scFile -Pattern 'STATE' |
      Select-Object -First 1).Line.Trim())
  $lines | Out-File -Encoding ascii $outFile
  Write-Host ''
  Write-Host ("lock_triggered=" + $locked.ToString().ToLower())
  Write-Host ("elapsed_seconds=" + $elapsed)
  if ($orig -ge 0) { Write-Host ("restored_lock_timeout=" + $orig) }
  Write-Host (Select-String -Path $scFile -Pattern 'STATE' |
      Select-Object -First 1).Line
  Write-Host 'DONE - press Enter to close'
  # Keep the console on screen for the host-side screenshot. The host presses
  # Enter to reach here, then captures; a bare Read-Host would have closed the
  # window before the capture landed.
  Start-Sleep -Seconds 20
  $null = Read-Host
}
"""


def guest_script(prefix: str, guest_port: int, seconds: int, wait: int) -> str:
    text = GUEST_SCRIPT
    text = text.replace("__PREFIX__", prefix)
    text = text.replace("__GUEST_PORT__", str(guest_port))
    text = text.replace("__SECONDS__", str(seconds))
    text = text.replace("__WAIT__", str(wait))
    # PowerShell wants CRLF; the share is a real Windows filesystem.
    return text.replace("\r\n", "\n").replace("\n", "\r\n")


def print_plan(args: argparse.Namespace, prefix: str) -> None:
    share = os.path.abspath(args.share)
    script = os.path.join(share, f"{prefix}.ps1")
    print(f"plan: vnc={args.vnc}")
    print(f"  1. preflight: {args.vncdo} on PATH, VNC reachable, share writable")
    print(f"  2. write guest script {script}")
    print("  3. VNC Run: open cmd, then type powershell -nop -ep bypass -f "
          f"\\\\host.lan\\Data\\{prefix}.ps1 at the prompt")
    print(f"  4. guest: read original lock_timeout via http://127.0.0.1:"
          f"{args.guest_port}/api/state, POST /api/lock-timeout?seconds={args.seconds}")
    print("  5. guest: request http://<guest-lan-ip>:<port>/api/state once to "
          "arm the idle timer (non-loopback peer)")
    print(f"  6. guest: poll remote /api/state every 2 s up to {args.wait}s "
          "until locked=true")
    print(f"  7. guest: sc query moLinkSession -> {prefix}_sc.txt, restore the "
          "original timeout in finally")
    print(f"  8. host: wait for {prefix}_out.txt, capture screenshot {args.out}")
    print("  9. host: print lock_triggered, the STATE line and the restored value")
    print(f"  (share cache can delay the script; launch retried up to "
          f"{args.launch_timeout}s)")


def read_text(path: str) -> str:
    with open(path, "r", encoding="ascii", errors="replace") as handle:
        return handle.read()


def wait_for(paths: list[str], timeout: float, predicate) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if all(os.path.exists(p) for p in paths) and predicate():
            return True
        time.sleep(2.0)
    return False


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Verify moLink's idle lock on the Windows VM over VNC."
    )
    parser.add_argument("--vnc", default="127.0.0.1::5900",
                        help="VNC server, vncdo spelling (default %(default)s)")
    parser.add_argument("--vncdo", default="vncdo",
                        help="vncdotool CLI (default %(default)s)")
    parser.add_argument("--share", default="/home/zwy/vms/share",
                        help="host side of \\\\host.lan\\Data (default %(default)s)")
    parser.add_argument("--guest-port", type=int, default=DEFAULT_GUEST_PORT,
                        help="core port inside the guest (default %(default)s)")
    parser.add_argument("--seconds", type=int, default=60,
                        help="idle-lock timeout to apply (default %(default)s s)")
    parser.add_argument("--wait", type=int, default=150,
                        help="seconds to wait for the lock in the guest "
                             "(default %(default)s)")
    parser.add_argument("--out", default="/tmp/windows_lock.png",
                        help="screenshot path (default %(default)s)")
    parser.add_argument("--launch-timeout", type=int, default=420,
                        help="how long to retry the launch through the share "
                             "cache (default %(default)s s)")
    parser.add_argument("--run-field", default="%d,%d" % DEFAULT_RUN_FIELD,
                        help="x,y of the Run dialog's Open field, or 'none' "
                             "if it already has focus (default %(default)s)")
    parser.add_argument("--dry-run", action="store_true",
                        help="print the plan without touching the VM")
    args = parser.parse_args()

    # No underscore in the name: `vncdo type` drops Shift, so a typed `_`
    # arrives as `-` and the launched path would not exist.
    prefix = "w3lock" + time.strftime("%H%M%S")
    if args.dry_run:
        print_plan(args, prefix)
        return 0

    try:
        vnc_probe(args.vnc)
    except OSError as error:
        print(f"error: VNC {args.vnc} unreachable: {error}", file=sys.stderr)
        return 2
    if not os.path.isdir(args.share):
        print(f"error: share {args.share} is not a directory", file=sys.stderr)
        return 2
    run_field: tuple[int, int] | None
    if args.run_field == "none":
        run_field = None
    else:
        try:
            x, y = args.run_field.split(",")
            run_field = (int(x), int(y))
        except ValueError:
            print(f"error: bad --run-field {args.run_field!r}; expected x,y "
                  "or none", file=sys.stderr)
            return 2

    script_path = os.path.join(args.share, f"{prefix}.ps1")
    out_path = os.path.join(args.share, f"{prefix}_out.txt")
    sc_path = os.path.join(args.share, f"{prefix}_sc.txt")
    start_path = os.path.join(args.share, f"{prefix}_start.txt")
    with open(script_path, "w", encoding="ascii", newline="") as handle:
        handle.write(guest_script(prefix, args.guest_port, args.seconds,
                                  args.wait))
    vnc = Vnc(args.vncdo, args.vnc, run_field)

    command_line = (
        "powershell -nop -ep bypass -f "
        f"\\\\host.lan\\Data\\{os.path.basename(script_path)}"
    )
    print(f"launch: cmd -> {command_line}", flush=True)
    launch_deadline = time.time() + args.launch_timeout
    attempts = 0
    started = False
    while not started and time.time() < launch_deadline:
        attempts += 1
        try:
            vnc.open_console(command_line)
        except RuntimeError as error:
            print(f"warning: {error}", file=sys.stderr)
        started = wait_for([start_path], min(45.0, max(1.0, launch_deadline -
                              time.time())), lambda: True)
        if not started:
            print(f"  script not visible yet (attempt {attempts}); the guest "
                  "share cache can lag a few minutes", flush=True)
    if not started:
        print("error: the guest never started the script", file=sys.stderr)
        return 2

    total = args.wait + 90
    done = wait_for([out_path, sc_path], total,
                    lambda: "lock_triggered=" in read_text(out_path))
    if not done:
        print("error: no result file; see the guest for the console error",
              file=sys.stderr)
        return 2

    time.sleep(1.5)
    try:
        vnc.run("key", "enter")  # release the guest's Read-Host first
        time.sleep(1.0)
        vnc.capture(args.out)
    except RuntimeError as error:
        print(f"warning: screenshot failed: {error}", file=sys.stderr)

    report = read_text(out_path)
    sc_text = read_text(sc_path)
    triggered = re.search(r"lock_triggered=(true|false)", report)
    restored = re.search(r"restored_lock_timeout=(\d+)", report)
    state = re.search(r"^\s*STATE\s*:\s*\d+.*$", sc_text, re.MULTILINE)
    print(f"guest_out={out_path}")
    print(f"sc_query={sc_path}")
    print(f"screenshot={os.path.abspath(args.out)}")
    for line in report.splitlines():
        if line.startswith(("guest_ip=", "set_lock_timeout=",
                            "remote_unlocked_before=", "elapsed_seconds=",
                            "armed_remote_request=", "pre_unlock=",
                            "locked_remote_settings_status=", "unlock_after=",
                            "error=", "restore_error=", "restore_skipped=")):
            print(line)
    print(f"lock_triggered={triggered.group(1) if triggered else 'unknown'}")
    if state:
        print(f"sc_state={state.group(0).strip()}")
    if restored:
        print(f"restored_lock_timeout={restored.group(1)}")
    else:
        print("warning: the guest did not confirm restoring the old timeout",
              file=sys.stderr)

    if triggered is None:
        return 2
    before = re.search(r"remote_unlocked_before=(true|false)", report)
    if before and before.group(1) == "false":
        print("error: the host was already locked before the timeout was "
              "applied; this run proves nothing", file=sys.stderr)
        return 2
    if triggered.group(1) == "true":
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
