#!/usr/bin/env python3
"""Assert that a core log shows the M3 dataplane really riding on QUIC.

Reads a core log (stderr + diagnostic output) and requires, in order:

  1. ``relay attempt protocol=quic result=ok ...``
  2. a later ``session transport=quic-relay ...`` or ``session transport=http3 ...``

Usage:
  python3 tools/quic_dataplane_assert.py --log /tmp/m3-core.log
  python3 tools/quic_dataplane_assert.py --selftest

Exit code 0 on success, 1 on a failed assertion or a malformed log.
The script never talks to the network; it only inspects text.
"""

import argparse
import re
import sys
from dataclasses import dataclass
from typing import List, Optional, Tuple

# `relay attempt protocol=quic result=ok reason=ready`
RELAY_ATTEMPT_RE = re.compile(r"relay attempt protocol=(\S+) result=(ok|fail)\b")
# `session transport=quic-relay path=relay protocol=quic`
SESSION_TRANSPORT_RE = re.compile(
    r"session transport=(\S+) path=(\S+) protocol=(\S+)"
)
# Labels that mean control/file bytes are carried by QUIC.
QUIC_SESSION_LABELS = frozenset({"quic-relay", "http3"})


@dataclass
class Verdict:
    ok: bool
    reason: Optional[str] = None
    relay_lines: List[str] = None
    session_lines: List[str] = None
    quic_attempt_no: Optional[int] = None   # 1-based line number
    quic_attempt_ordinal: Optional[int] = None  # position among relay attempts
    quic_attempt_text: Optional[str] = None
    session_line_no: Optional[int] = None
    session_text: Optional[str] = None


def check(lines: List[str]) -> Verdict:
    """Evaluate already-split log lines. Pure function; used by --selftest."""
    relay_seen: List[str] = []          # every relay-attempt line, in order
    session_seen: List[str] = []        # every session-transport line, in order
    quic_ok_at: Optional[int] = None    # line index of first quic ok attempt
    quic_ok_text: Optional[str] = None
    quic_ok_no: Optional[int] = None    # 1-based line number
    quic_ok_ordinal: Optional[int] = None  # position among relay attempts

    for index, raw in enumerate(lines):
        line = raw.rstrip("\r\n")
        relay = RELAY_ATTEMPT_RE.search(line)
        if relay:
            relay_seen.append(line)
            protocol, result = relay.group(1), relay.group(2)
            if protocol == "quic" and result == "ok" and quic_ok_at is None:
                quic_ok_at = index
                quic_ok_text = line
                quic_ok_no = index + 1
                quic_ok_ordinal = len(relay_seen)
        session = SESSION_TRANSPORT_RE.search(line)
        if session:
            session_seen.append(line)

    # Require the session to start *after* the successful QUIC attempt: an
    # earlier tcp/ws session, or an http3 session started before the ladder
    # picked QUIC, must not satisfy the assertion.
    session_match: Optional[Tuple[int, str]] = None
    if quic_ok_at is not None:
        for index, line in enumerate(lines):
            if index <= quic_ok_at:
                continue
            session = SESSION_TRANSPORT_RE.search(line)
            if session and session.group(1) in QUIC_SESSION_LABELS:
                session_match = (index + 1, line.rstrip("\r\n"))
                break

    if quic_ok_at is None:
        reason = "no `relay attempt protocol=quic result=ok` line"
    elif session_match is None:
        reason = (
            "no `session transport=quic-relay` / `session transport=http3` "
            "line after the successful QUIC relay attempt"
        )
    else:
        reason = None

    return Verdict(
        ok=reason is None,
        reason=reason,
        relay_lines=relay_seen,
        session_lines=session_seen,
        quic_attempt_no=quic_ok_no,
        quic_attempt_ordinal=quic_ok_ordinal,
        quic_attempt_text=quic_ok_text,
        session_line_no=session_match[0] if session_match else None,
        session_text=session_match[1] if session_match else None,
    )


def report(verdict: Verdict, stream=sys.stdout) -> None:
    if verdict.ok:
        print(
            "PASS: relay attempt #%d `%s` (line %d)"
            % (
                verdict.quic_attempt_ordinal,
                verdict.quic_attempt_text,
                verdict.quic_attempt_no,
            ),
            file=stream,
        )
        print(
            "PASS: dataplane session `%s` (line %s)"
            % (verdict.session_text, verdict.session_line_no),
            file=stream,
        )
        return

    print("FAIL: %s" % verdict.reason, file=stream)
    print("--- relay attempt lines found (%d) ---" % len(verdict.relay_lines), file=stream)
    if verdict.relay_lines:
        for line in verdict.relay_lines:
            print(line, file=stream)
    else:
        print("(none)", file=stream)
    print(
        "--- first %d session transport lines found ---"
        % min(5, len(verdict.session_lines)),
        file=stream,
    )
    if verdict.session_lines:
        for line in verdict.session_lines[:5]:
            print(line, file=stream)
    else:
        print("(none)", file=stream)


SELFTEST_PASS_LOG = """\
molink core 0.12.161 starting
relay attempt protocol=quic result=fail reason=timeout
relay attempt protocol=tcp result=ok reason=ready
session transport=tcp-relay path=relay protocol=tcp
relay reconnect 1
relay attempt protocol=quic result=ok reason=ready
session transport=quic-relay path=relay protocol=quic
"""

SELFTEST_FAIL_LOG = """\
molink core 0.12.161 starting
relay attempt protocol=quic result=fail reason=refused
relay attempt protocol=tcp result=ok reason=ready
session transport=tcp-relay path=relay protocol=tcp
session transport=ws path=direct protocol=websocket
"""


def selftest() -> int:
    cases = [
        ("quic-relay after successful quic attempt", SELFTEST_PASS_LOG, True),
        ("tcp fallback only, no quic-relay/http3", SELFTEST_FAIL_LOG, False),
    ]
    failed = 0
    for name, text, expected_ok in cases:
        verdict = check(text.splitlines())
        got = "PASS" if verdict.ok else "FAIL"
        want = "PASS" if expected_ok else "FAIL"
        if verdict.ok != expected_ok:
            failed += 1
            print("selftest FAIL: %s: expected %s, got %s" % (name, want, got))
            report(verdict)
        else:
            print("selftest ok: %s -> %s" % (name, got))
    if failed:
        print("selftest: FAILED (%d case(s))" % failed)
        return 1
    print("selftest: PASS")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Assert that a core log carries control/file data over QUIC."
    )
    parser.add_argument(
        "--log",
        help="core log file to inspect (stderr + diagnostic log); '-' reads stdin",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the built-in pass/fail sample-log checks",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()
    if not args.log:
        parser.error("either --log <file> or --selftest is required")

    if args.log == "-":
        lines = sys.stdin.read().splitlines()
    else:
        try:
            with open(args.log, "r", encoding="utf-8", errors="replace") as handle:
                lines = handle.read().splitlines()
        except OSError as exc:
            print("error: cannot read %s: %s" % (args.log, exc), file=sys.stderr)
            return 2

    verdict = check(lines)
    report(verdict)
    return 0 if verdict.ok else 1


if __name__ == "__main__":
    sys.exit(main())
