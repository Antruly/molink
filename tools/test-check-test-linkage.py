#!/usr/bin/env python3
"""Tests for tools/check-test-linkage.py.

A checker that only ever prints "ok" is indistinguishable from one whose
pattern stopped matching. The fixtures cover the helper call, the hand-listed
source that broke the MSVC link, the target that skips net/endpoint entirely,
and the UNIX-only target that never reaches MSVC.

Usage (from the repository root):
    python3 tools/test-check-test-linkage.py
"""

from __future__ import annotations

import importlib.util
import pathlib
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECKER = ROOT / "tools/check-test-linkage.py"


def load_checker():
    spec = importlib.util.spec_from_file_location("check_test_linkage", CHECKER)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot import {CHECKER}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HELPED = """\
function(molink_link_endpoint_text target)
  target_sources(${target} PRIVATE src/net/endpoint.cpp)
endfunction()

add_executable(molink-core-protocol-test
  tests/frame_packet_test.cpp
  src/protocol/frame_packet.cpp
)

add_executable(molink-core-config-test
  tests/config_test.cpp
  src/config.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-config-test)
"""

HAND_LISTED = """\
add_executable(molink-core-config-test
  tests/config_test.cpp
  src/config.cpp
  src/util.cpp
  src/net/endpoint.cpp
)
"""

MISSING_ENDPOINT = """\
add_executable(molink-core-config-test
  tests/config_test.cpp
  src/config.cpp
  src/util.cpp
)
"""

UNIX_ONLY = """\
add_executable(molink-core-config-test
  tests/config_test.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-config-test)

if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-id-register-test
    tests/id_register_diagnostics_test.cpp
    src/util.cpp
    src/net/endpoint.cpp
  )
endif()
"""

MIXED = """\
add_executable(molink-core-config-test
  tests/config_test.cpp
  src/util.cpp
)
if(UNIX)
  add_executable(molink-core-id-source-test
    tests/id_source_of_truth_test.cpp
    src/util.cpp
    src/net/endpoint.cpp
  )
endif()
"""

UNRELATED = """\
add_executable(molink-core-protocol-test
  tests/frame_packet_test.cpp
  src/protocol/frame_packet.cpp
)
"""

# (name, cmake text, expected problem count)
CASES = [
    ("helper call counts", HELPED, 0),
    ("hand-listed endpoint source is reported", HAND_LISTED, 1),
    ("missing endpoint source is reported", MISSING_ENDPOINT, 1),
    ("a UNIX-only target never reaches MSVC", UNIX_ONLY, 0),
    ("a UNIX-only target does not hide a Windows one", MIXED, 1),
    ("a tree with no Windows util.cpp target means the rule stopped matching",
     UNRELATED, 1),
]


def main() -> int:
    module = load_checker()
    failures = 0
    for name, text, expected in CASES:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "CMakeLists.txt"
            path.write_text(text, encoding="utf-8")
            problems = module.check(path)
        if len(problems) != expected:
            print(f"FAIL: {name}: expected {expected} problem(s), got {problems}")
            failures += 1
        else:
            print(f"ok: {name}")
    if failures:
        print(f"{failures} of {len(CASES)} cases failed")
        return 1
    print(f"test linkage checker: {len(CASES)} cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
