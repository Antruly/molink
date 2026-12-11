#!/usr/bin/env python3
"""Assert a core log proves the control/file data plane really ran on QUIC.

The M3 contract has two observable halves, written to stderr at different
moments:

  1. the relay ladder reports the attempt that carried the session:
     `relay attempt protocol=quic result=ok reason=ready`
  2. the session reports the carrier it settled on:
     `session transport=quic-relay path=relay protocol=quic`

This script takes a captured core log and checks that (1) a QUIC relay
attempt succeeded and (2) a QUIC session line appears *after* that attempt.
The ordering check is the point: a QUIC attempt from an earlier connection
must not make a later WebSocket session look like it ran on QUIC.

Usage:
    python3 tools/quic_dataplane_assert.py --log /tmp/m3relay/host.log
    python3 tools/quic_dataplane_assert.py --selftest

`--selftest` runs the same verdict function over inline logs, including the
failure shapes, so the script itself is checkable without a host.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import re
import sys

# `reason=` follows on the same line; the protocol/result pair is the contract.
RELAY_ATTEMPT = re.compile(r"relay attempt protocol=(\S+) result=(ok|fail)\b")
# `session transport.fallback ...` is a different line; `=` after `transport`
# keeps the two apart.
SESSION_TRANSPORT = re.compile(r"session transport=(\S+)")


def relay_attempts(lines):
    """[(line number, protocol, ok)] for every `relay attempt` line."""
    found = []
    for number, line in enumerate(lines, 1):
        match = RELAY_ATTEMPT.search(line)
        if match:
            found.append((number, match.group(1), match.group(2) == "ok"))
    return found


def session_transports(lines):
    """[(line number, label)] for every `session transport=` line."""
    found = []
    for number, line in enumerate(lines, 1):
        match = SESSION_TRANSPORT.search(line)
        if match:
            found.append((number, match.group(1)))
    return found


def quic_session_label(label):
    """True when a session carrier label means the session ran over QUIC."""
    return label == "quic-relay" or label.startswith("http3")


def verify(lines):
    """(ok, detail). `detail` says what was missing, or which lines prove it."""
    attempts = relay_attempts(lines)
    sessions = session_transports(lines)

    # Pair the first successful QUIC attempt that has a QUIC session line after
    # it with that session line. Earlier attempts on their own prove nothing.
    for attempt_no, protocol, ok in attempts:
        if protocol != "quic" or not ok:
            continue
        for session_no, label in sessions:
            if session_no > attempt_no and quic_session_label(label):
                return True, (
                    f"line {attempt_no}: relay attempt protocol=quic result=ok; "
                    f"line {session_no}: session transport={label}")

    missing = []
    if not any(protocol == "quic" and ok for _, protocol, ok in attempts):
        missing.append("no successful `relay attempt protocol=quic result=ok`")
    if not any(quic_session_label(label) for _, label in sessions):
        missing.append(
            "no `session transport=quic-relay` or `session transport=http3*`")
    if not missing:
        missing.append(
            "a QUIC relay attempt succeeded, but no QUIC session line follows it")
    return False, "; ".join(missing)


def report(lines):
    """Print the verdict plus the evidence a failing run needs to be read."""
    ok, detail = verify(lines)
    if ok:
        print(f"ok: {detail}")
        return 0

    print(f"FAIL: {detail}")
    attempts = relay_attempts(lines)
    if attempts:
        print("--- relay attempt lines ---")
        for number, protocol, was_ok in attempts:
            print(f"line {number}: relay attempt protocol={protocol} "
                  f"result={'ok' if was_ok else 'fail'}")
    else:
        print("--- relay attempt lines ---\n(none)")
    sessions = session_transports(lines)
    print("--- first 5 session transport lines ---")
    if not sessions:
        print("(none)")
    for number, label in sessions[:5]:
        print(f"line {number}: session transport={label}")
    if len(sessions) > 5:
        print(f"... {len(sessions) - 5} more")
    return 1


PASS_RELAY = """\
relay endpoint quic 127.0.0.1:49681
relay attempt protocol=quic result=ok reason=ready
session transport=quic-relay path=relay protocol=quic
"""

PASS_HTTP3 = """\
relay attempt protocol=tcp result=fail reason=timeout
relay attempt protocol=quic result=ok reason=ready
INFO session.transport transport=http3-relay protocol=http3 path=relay carrier=quic
session transport=http3-relay path=relay protocol=http3
"""

# The direct HTTP/3 form the docs cite as the alternative verdict: no relay,
# but the session still landed on a QUIC-based carrier after the attempt.
PASS_HTTP3_DIRECT = """\
relay attempt protocol=quic result=ok reason=ready
session transport=http3 path=direct protocol=quic
"""

FAIL_NEVER_QUIC = """\
relay attempt protocol=quic result=fail reason=timeout
relay attempt protocol=tcp result=ok reason=ready
session transport=ws-relay path=relay protocol=websocket
"""

FAIL_QUIC_THEN_TCP = """\
relay attempt protocol=quic result=ok reason=ready
session transport=tcp-relay path=relay protocol=tcp
"""

FAIL_NO_ATTEMPT = """\
session transport=quic-relay path=relay protocol=quic
"""

# The ordering check is the whole point: a QUIC session line that predates the
# successful attempt belongs to an earlier connection and proves nothing.
FAIL_SESSION_BEFORE_ATTEMPT = """\
session transport=quic-relay path=relay protocol=quic
relay attempt protocol=quic result=ok reason=ready
"""

FAIL_STALE_ATTEMPT = """\
relay attempt protocol=quic result=ok reason=ready
session transport=quic-relay path=relay protocol=quic
session closed
relay attempt protocol=quic result=fail reason=timeout
session transport=ws-relay path=relay protocol=websocket
"""

# The diagnostic is capped at five session lines; a long reconnect history must
# not bury the tail of the log under `session transport` noise.
FAIL_MANY_SESSIONS = """\
relay attempt protocol=quic result=fail reason=timeout
session transport=ws-relay path=relay protocol=websocket
session transport=tcp-relay path=relay protocol=tcp
session transport=ws-relay path=relay protocol=websocket
session transport=tcp-relay path=relay protocol=tcp
session transport=ws-relay path=relay protocol=websocket
session transport=tcp-relay path=relay protocol=tcp
session transport=ws-relay path=relay protocol=websocket
"""


def selftest():
    """Run verdicts over inline logs; print each check and its outcome."""
    cases = [
        ("relay QUIC attempt then quic-relay session", PASS_RELAY, True),
        ("relay QUIC attempt then http3 session", PASS_HTTP3, True),
        ("relay QUIC attempt then direct http3 session", PASS_HTTP3_DIRECT, True),
        ("QUIC never succeeded, fell back to ws", FAIL_NEVER_QUIC, False),
        ("QUIC succeeded but session ran on TCP", FAIL_QUIC_THEN_TCP, False),
        ("QUIC session with no relay attempt", FAIL_NO_ATTEMPT, False),
        ("QUIC session line before the attempt", FAIL_SESSION_BEFORE_ATTEMPT, False),
        # A later fallback does not erase the QUIC session that came before it:
        # the verdict is about whether QUIC carried a session, not the last one.
        ("QUIC session followed by a later WS fallback", FAIL_STALE_ATTEMPT, True),
    ]
    failures = 0
    for title, text, expected in cases:
        lines = text.splitlines()
        ok, detail = verify(lines)
        verdict = "PASS" if ok == expected else "FAIL"
        if ok != expected:
            failures += 1
            print(f"{verdict}: {title}: expected {expected}, got {ok} ({detail})")
        else:
            print(f"{verdict}: {title}: {detail}")

    # A failing verdict must still print both evidence sections.
    buffer = io.StringIO()
    with contextlib.redirect_stdout(buffer):
        diagnostic = report(FAIL_NEVER_QUIC.splitlines())
    output = buffer.getvalue()
    missing_sections = [
        section for section in ("--- relay attempt lines ---",
                                "--- first 5 session transport lines ---")
        if section not in output]
    if diagnostic != 1 or missing_sections:
        failures += 1
        print(f"FAIL: report() exit={diagnostic}, missing sections="
              f"{missing_sections or 'none'}")
    else:
        print("PASS: a failing log prints both evidence sections and exits 1")

    # ...and it must stop at five session lines, saying how many were hidden.
    buffer = io.StringIO()
    with contextlib.redirect_stdout(buffer):
        diagnostic = report(FAIL_MANY_SESSIONS.splitlines())
    output = buffer.getvalue()
    shown = [line for line in output.splitlines()
             if line.startswith("line ") and "session transport=" in line]
    total = len(session_transports(FAIL_MANY_SESSIONS.splitlines()))
    problems = []
    if diagnostic != 1:
        problems.append(f"exit={diagnostic}")
    if len(shown) != 5:
        problems.append(f"showed {len(shown)} session lines, want 5")
    if f"... {total - 5} more" not in output:
        problems.append("no `... N more` tail")
    if problems:
        failures += 1
        print(f"FAIL: session lines are not capped at 5: {', '.join(problems)}")
    else:
        print("PASS: a long log shows exactly 5 session lines plus a hidden count")

    # `--log -` must read the captured log straight from a pipe.
    buffer = io.StringIO()
    saved_stdin = sys.stdin
    sys.stdin = io.StringIO(PASS_RELAY)
    try:
        with contextlib.redirect_stdout(buffer):
            piped = main(["--log", "-"])
    finally:
        sys.stdin = saved_stdin
    if piped != 0:
        failures += 1
        print(f"FAIL: --log - exit={piped}, want 0 ({buffer.getvalue().strip()})")
    else:
        print("PASS: --log - reads a piped log")
    return 1 if failures else 0


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Assert a core log shows the session ran over QUIC.")
    parser.add_argument("--log", metavar="FILE",
                        help="core log file to check ('-' for stdin)")
    parser.add_argument("--selftest", action="store_true",
                        help="check the verdict against inline sample logs")
    args = parser.parse_args(argv)

    if args.selftest:
        if args.log:
            parser.error("--selftest and --log are mutually exclusive")
        return selftest()

    if not args.log:
        parser.error("--log is required unless --selftest is given")

    try:
        if args.log == "-":
            lines = sys.stdin.read().splitlines()
        else:
            with open(args.log, "r", encoding="utf-8", errors="replace") as handle:
                lines = handle.read().splitlines()
    except OSError as error:
        print(f"FAIL: cannot read {args.log}: {error}")
        return 1
    return report(lines)


if __name__ == "__main__":
    sys.exit(main())
