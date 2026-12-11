#!/usr/bin/env python3
"""Every test target that builds on Windows must link Winsock with util.cpp.

util.cpp classifies peer addresses through net::endpoint, and net/endpoint.cpp
calls inet_pton, which on Windows lives in ws2_32. Listing `src/net/endpoint.cpp`
by hand gives Linux a working binary and MSVC

    endpoint.obj : error LNK2019: unresolved external symbol __imp_inet_pton

which only shows up in the Functional `windows` job a few minutes after the
pull request is opened. `molink_link_endpoint_text(<target>)` adds the source
and the Winsock library together; this gate fails when a target takes the
source without the library.

Targets guarded by an `if(...)` that only holds on UNIX/macOS never reach MSVC,
so they are skipped rather than reported.

Run from the repository root; exits non-zero and names the target.
"""

from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CMAKE = ROOT / "backend/CMakeLists.txt"

HELPER = "molink_link_endpoint_text"
UTIL = "src/util.cpp"
ENDPOINT = "src/net/endpoint.cpp"

# An enclosing `if(...)` with any of these tokens keeps the target off Windows.
NON_WINDOWS = ("UNIX", "APPLE", "MOLINK_HAVE_X11", "MOLINK_HAVE_WAYLAND")


def _argument(text: str, start: int) -> tuple[str, int]:
    """Return the parenthesised argument starting at `start` and its end."""
    depth = 1
    index = start
    while index < len(text) and depth > 0:
        char = text[index]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        index += 1
    return text[start:index - 1], index


def executables(text: str) -> list[tuple[str, str, list[str]]]:
    """Yield (target, body, enclosing if conditions) for each add_executable."""
    stack: list[str] = []
    found = []
    token = re.compile(r"\b(if|endif|add_executable)\s*\(")
    for match in token.finditer(text):
        kind = match.group(1)
        argument, _ = _argument(text, match.end())
        if kind == "if":
            stack.append(argument)
        elif kind == "endif":
            if stack:
                stack.pop()
        else:
            name = argument.split(None, 1)[0] if argument.strip() else ""
            found.append((name.strip(), argument, list(stack)))
    return found


def check(path: pathlib.Path) -> list[str]:
    text = path.read_text(encoding="utf-8")
    called = set(re.findall(rf"{HELPER}\s*\(\s*([\w-]+)\s*\)", text))
    problems = []
    checked = 0
    for target, body, conditions in executables(text):
        if UTIL not in body:
            continue
        if any(token in " ".join(conditions) for token in NON_WINDOWS):
            continue
        checked += 1
        if target in called:
            continue
        detail = ("lists the source without the Winsock library"
                  if ENDPOINT in body else "never adds net/endpoint")
        problems.append(f"{target}: compiles {UTIL} but {detail}; call "
                        f"{HELPER}({target})")
    if checked == 0:
        problems.append(f"no Windows test target compiles {UTIL}; the rule "
                        "stopped matching")
    return problems


def main() -> int:
    problems = check(CMAKE)
    if problems:
        for problem in problems:
            print(problem)
        return 1
    print("test linkage ok: every Windows target with util.cpp links net/endpoint")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
