#!/usr/bin/env python3
"""The soak probe reads host RSS on Linux, Windows and macOS.

The 24 h soak's memory rule used to depend on /proc/<pid>/status alone, so a
Windows or macOS host could only report "no readable VmRSS" and the matrix's
memory column had no sampler. The probe now asks tasklist on Windows and ps on
macOS; this file pins the parsers against real output captured from the
Windows 10 guest (`tasklist /FI "PID eq 8072" /FO CSV /NH` for a running
molink-core.exe) and against the failure shapes each tool prints when the pid
is gone or protected.
"""

from __future__ import annotations

import importlib.util
import os
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

try:  # the probe needs websockets at runtime; the parsers do not
    import websockets  # noqa: F401
except ImportError:
    sys.modules["websockets"] = types.ModuleType("websockets")

spec = importlib.util.spec_from_file_location("soak_test", ROOT / "tools" / "soak_test.py")
soak_test = importlib.util.module_from_spec(spec)
sys.modules["soak_test"] = soak_test  # dataclasses resolves annotations via sys.modules
spec.loader.exec_module(soak_test)

failures: list[str] = []


def check(condition: bool, what: str) -> None:
    if condition:
        print(f"ok: {what}")
    else:
        failures.append(what)
        print(f"FAIL: {what}")


# Captured on the Windows 10 guest from a running moLink core.
WIN_OUTPUT = (
    '"System","4","Services","0","32 K"\r\n'
    '"explorer.exe","4592","Console","1","363,204 K"\r\n'
    '"molink-core.exe","8072","Console","1","68,336 K"\r\n'
)


def main() -> int:
    check(soak_test.parse_tasklist_rss_kb(WIN_OUTPUT, 8072) == 68336,
          "tasklist memory of molink-core.exe (68,336 K) parses to 68336 KiB")
    check(soak_test.parse_tasklist_rss_kb(WIN_OUTPUT, 4) == 32,
          "tasklist memory of a system pid (32 K) parses to 32 KiB")
    check(soak_test.parse_tasklist_rss_kb(WIN_OUTPUT, 4592) == 363204,
          "tasklist thousands separator is stripped (363,204 K -> 363204)")
    check(soak_test.parse_tasklist_rss_kb(WIN_OUTPUT, 7777) is None,
          "a pid missing from tasklist output yields None")
    check(soak_test.parse_tasklist_rss_kb(
              "INFO: No tasks are running which match the specified criteria.\r\n",
              8072) is None,
          "tasklist's no-match INFO line yields None")
    check(soak_test.parse_tasklist_rss_kb(
              '"Secure System","196","Services","0","N/A"\r\n', 196) is None,
          "tasklist's N/A memory column (protected process) yields None")
    check(soak_test.parse_tasklist_rss_kb(
              '"molink-core.exe","8072","Console","1","68.336 K"\r\n', 8072) == 68336,
          "a locale that uses '.' as thousands separator still parses to 68336")
    check(soak_test.parse_tasklist_rss_kb(
              '"molink-core.exe","8072","Console","1","68,336"\r\n', 8072) is None,
          "a memory column without its K unit yields None instead of a guess")
    check(soak_test.parse_tasklist_rss_kb("", 8072) is None,
          "empty tasklist output yields None")

    check(soak_test.parse_ps_rss_kb(" 68336\n") == 68336,
          "ps -o rss= output parses to KiB")
    check(soak_test.parse_ps_rss_kb("  68336  \n") == 68336,
          "ps output with surrounding spaces parses to KiB")
    check(soak_test.parse_ps_rss_kb("") is None,
          "empty ps output yields None")
    check(soak_test.parse_ps_rss_kb("ps: illegal argument: bad\n") is None,
          "ps error text yields None")

    calls: list[list[str]] = []

    def win_run(args: list[str]) -> str:
        calls.append(list(args))
        return WIN_OUTPUT

    check(soak_test.host_rss_kb(8072, platform="win32", run=win_run) == 68336,
          "win32 dispatch returns the tasklist reading")
    check(calls == [["tasklist", "/FI", "PID eq 8072", "/FO", "CSV", "/NH"]],
          f"win32 dispatch asks tasklist for that pid ({calls})")
    check(soak_test.host_rss_kb(8072, platform="win32", run=lambda _args: "") is None,
          "win32 dispatch returns None when tasklist is unavailable")

    mac_calls: list[list[str]] = []

    def mac_run(args: list[str]) -> str:
        mac_calls.append(list(args))
        return " 68336\n"

    check(soak_test.host_rss_kb(8072, platform="darwin", run=mac_run) == 68336,
          "macOS dispatch returns the ps reading")
    check(mac_calls == [["ps", "-o", "rss=", "-p", "8072"]],
          f"macOS dispatch asks ps for that pid ({mac_calls})")

    def unexpected(_args: list[str]) -> str:
        raise AssertionError("a platform without a sampler must not run a command")

    check(soak_test.host_rss_kb(8072, platform="freebsd13", run=unexpected) is None,
          "an unknown platform yields None without spawning a command")

    self_kb = soak_test.host_rss_kb(os.getpid(), platform="linux")
    check(self_kb is not None and self_kb > 0,
          f"Linux /proc sampling still reads this process ({self_kb} KiB)")
    check(soak_test.host_rss_kb(999999999, platform="linux") is None,
          "Linux sampling of a missing pid yields None")

    check(soak_test.rss_problem_note(123, platform="linux")
          == "host pid 123 has no readable VmRSS",
          "Linux keeps the existing VmRSS wording")
    check(soak_test.rss_problem_note(123, platform="win32")
          == "host pid 123 is not in tasklist output",
          "Windows names tasklist in the no-reading note")
    check(soak_test.rss_problem_note(123, platform="darwin")
          == "host pid 123 is not in ps output",
          "macOS names ps in the no-reading note")

    if failures:
        print(f"FAIL: {len(failures)} soak RSS checks failed")
        return 1
    print("PASS: soak RSS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
