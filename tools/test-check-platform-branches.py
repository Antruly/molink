#!/usr/bin/env python3
"""Tests for tools/check-platform-branches.py.

A checker that only ever prints "ok" is indistinguishable from one whose
pattern stopped matching. Each case below is a small file tree where one
invariant in docs/refactor-plan.md §2.1 is bent, and the expected answer says
whether that bend is a violation.

Usage (from the repository root):
    python3 tools/test-check-platform-branches.py
"""

from __future__ import annotations

import importlib.util
import pathlib
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECKER = ROOT / "tools/check-platform-branches.py"


def load_checker():
    spec = importlib.util.spec_from_file_location("check_platform_branches",
                                                  CHECKER)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot import {CHECKER}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# (relative path under backend/src, body, expected violation count)
CASES = [
    (
        "platform/platform_clipboard.cpp",
        "#if defined(_WIN32)\nreturn 1;\n#endif\n",
        0,
        "platform/ owns the branches",
    ),
    (
        "capture/windows_capture.cpp",
        "#if defined(_WIN32)\nint x = 1;\n#endif\n",
        0,
        "a file named after its platform may branch on it",
    ),
    (
        "clipboard/clipboard_image_win.cpp",
        "#if defined(_WIN32)\nint x = 1;\n#endif\n",
        0,
        "the _win suffix declares the platform",
    ),
    (
        "capture/pipeline.cpp",
        "#include <cstdint>\n#if defined(_WIN32)\nint x = 1;\n#else\nint x = 2;\n#endif\n",
        1,
        "shared capture code cannot pick a value per platform",
    ),
    (
        "session/session_controller.cpp",
        "#if defined(__APPLE__)\nvoid stop();\n#endif\n",
        1,
        "a declaration changes what the file builds on macOS",
    ),
    (
        "input/keymap.cpp",
        "#if defined(_WIN32)\n#include <windows.h>\nstatic_assert(vk::Back == VK_BACK,\n              \"VK_BACK changed\");\n#endif\n",
        0,
        "includes and compile-time checks never change behaviour",
    ),
    (
        "capture/x11_capture.cpp",
        "#if MOLINK_HAVE_X11\nint x = 1;\n#endif\n",
        0,
        "a feature macro describes the build, not the platform",
    ),
    (
        "input/keymap.cpp",
        "#if defined(_WIN32)\nstatic_assert(vk::Back == VK_BACK, \"changed\");\nint x = 1;\n#endif\n",
        1,
        "a static_assert does not license a statement after it",
    ),
    (
        "transport/relay.cpp",
        "#ifdef _MSC_VER\nint x = 1;\n#endif\n",
        1,
        "compiler branches are platform branches too",
    ),
]


def main() -> int:
    checker = load_checker()
    failures: list[str] = []

    with tempfile.TemporaryDirectory() as scratch:
        root = pathlib.Path(scratch)
        for index, (rel, body, want, why) in enumerate(CASES):
            case_root = root / str(index)
            target = case_root / "backend" / "src" / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(body, encoding="utf-8")
            found = checker.violations(case_root)
            if len(found) != want:
                failures.append(f"case {index} ({why}): got {len(found)} "
                                f"violation(s) {found}, want {want}")
        # A tree with no backend/src must be reported, not silently accepted.
        empty = root / "empty"
        empty.mkdir()
        try:
            checker.violations(empty)
        except SystemExit:
            pass
        else:
            failures.append("a tree without backend/src was accepted")

    if failures:
        for line in failures:
            print(line)
        print(f"{len(failures)} case(s) failed")
        return 1
    print(f"platform branch gate: {len(CASES)} cases ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
