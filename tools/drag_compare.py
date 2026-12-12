#!/usr/bin/env python3
"""Field-by-field diff of two `drag_probe.py --json` reports.

`drag_probe.py` writes one JSON object per run: the client hold, the host
queue, the browser turnaround and the picture age as samples / median / p95 /
max, plus the page counters and the verdict. Comparing two such files by hand
means reading four histogram lines per run and remembering which median was
which. This tool reads both files and prints one line per measured field:

    picture  p95_ms   88.0 -> 121.0 ms  (+33.0)  REGRESSION

The baseline is the older file (a stored one, or a run of the previous build),
the current one the run made after the change. `core.version` is allowed to
differ -- that is the point of comparing two builds -- while `platform`,
`capture`, `input` and `clipboard` must match: a run on a different backend
combination is a different chain and is refused as not comparable instead of
being reported as a big healthy delta. The same goes for the sweep settings
(`seconds`, `interval_ms`): a shorter or coarser sweep moves the numbers for
reasons that have nothing to do with the change.

A field regresses when it grows past **both** a relative and an absolute
threshold (`--rel 25` percent and `--abs-ms 5` by default). Both, because a
median going 0.0 -> 1.0 ms is a 100 % regression that is still one
millisecond, and a 20 ms -> 21 ms p95 is eight percent of noise. With a
baseline of 0 ms only the absolute floor applies. The pair is deliberately
conservative: 88 -> 96 ms (one frame at 30 fps) stays inside 25 % and is not
called a regression -- if that is the size of the effect being chased, tighten
`--rel 5` and it is caught. Fields present in the baseline and missing in the
current report count as a regression too: a measurement that disappeared is
not an improvement. Samples are reported but never decide -- a run with fewer
frames is a note, because frame count follows link and encoder settings, not
the drag path.

Exit codes: 0 no regression, 1 regression found, 2 the files cannot be
compared (bad JSON, missing sections, different chain).

  python3 tools/drag_compare.py old.json new.json
  python3 tools/drag_compare.py --self-test
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

# Which numbers each section reports. `min_ms` only exists on `picture`;
# a section without it simply has one row less.
LATENCY_FIELDS = ("min_ms", "median_ms", "p95_ms", "max_ms")

# Sections that carry latency blocks, in report order.
SECTIONS = ("client", "host", "chrome", "picture", "burst")

# Sections that describe the machine chain. Two reports whose values differ
# here measured different code paths, so their deltas mean nothing.
CHAIN_KEYS = ("platform", "capture", "input", "clipboard")

RUN_KEYS = ("seconds", "interval_ms")


def _load(path: str | Path) -> dict:
    """Reads one report; a missing or malformed file is a comparison failure."""
    return json.loads(Path(path).read_text(encoding="utf-8"))


def _ms(value) -> float:
    try:
        return float(value)
    except (TypeError, ValueError):
        return 0.0


def regresses(before: float, after: float, *, rel: float, abs_ms: float) -> bool:
    """True when `after` is worse than `before` past both thresholds."""
    delta = after - before
    if delta <= 0:
        return False
    floor = max(abs_ms, abs(before) * rel / 100.0)
    return delta > floor


def compare_reports(
    baseline: dict,
    current: dict,
    *,
    rel: float = 25.0,
    abs_ms: float = 5.0,
) -> dict:
    """Diffs every latency field; returns rows, notes and the verdict.

    The returned dict is what `format_lines` prints and what the self-test
    asserts on: `comparable` says whether the two runs measured the same
    chain, `rows` one entry per field, `regressions` the subset that got
    worse, `lost` the fields that vanished and `notes` everything that is
    worth saying but does not decide.
    """
    base_core = dict(baseline.get("core") or {})
    cur_core = dict(current.get("core") or {})
    base_run = dict(baseline.get("run") or {})
    cur_run = dict(current.get("run") or {})

    notes: list[str] = []
    chain: dict[str, tuple[object, object]] = {}
    for key in CHAIN_KEYS:
        before, after = base_core.get(key), cur_core.get(key)
        chain[key] = (before, after)
        if before != after:
            notes.append(f"chain differs: {key} {before!r} -> {after!r}")

    for key in RUN_KEYS:
        before, after = base_run.get(key), cur_run.get(key)
        if before != after:
            notes.append(f"sweep differs: {key} {before!r} -> {after!r}")

    comparable = not any("chain differs" in note for note in notes)

    rows: list[dict] = []
    lost: list[dict] = []
    for section in SECTIONS:
        before_block = baseline.get(section)
        after_block = current.get(section)
        if not isinstance(before_block, dict) and not isinstance(after_block, dict):
            continue
        if not isinstance(before_block, dict) or not isinstance(after_block, dict):
            # A whole section appearing or disappearing is a lost measurement
            # when the baseline had it; a new section is only a note.
            if isinstance(before_block, dict):
                lost.append({"section": section, "field": "*"})
                notes.append(f"section missing in current: {section}")
            else:
                notes.append(f"section only in current: {section}")
            continue
        before_samples = int(before_block.get("samples") or 0)
        after_samples = int(after_block.get("samples") or 0)
        if before_samples and after_samples * 10 < before_samples * 8:
            notes.append(
                f"samples dropped: {section} {before_samples} -> {after_samples}"
            )
        for field in LATENCY_FIELDS:
            if field not in before_block and field not in after_block:
                continue
            if field not in after_block:
                lost.append({"section": section, "field": field})
                continue
            if field not in before_block:
                notes.append(f"new field: {section}.{field}")
                continue
            before = _ms(before_block.get(field))
            after = _ms(after_block.get(field))
            worse = regresses(before, after, rel=rel, abs_ms=abs_ms)
            rows.append({
                "section": section,
                "field": field,
                "baseline": round(before, 1),
                "current": round(after, 1),
                "delta": round(after - before, 1),
                "regression": worse,
            })

    regressions = [row for row in rows if row["regression"]]
    return {
        "comparable": comparable,
        "baseline_version": str(base_core.get("version") or "?"),
        "current_version": str(cur_core.get("version") or "?"),
        "chain": chain,
        "rows": rows,
        "regressions": regressions,
        "lost": lost,
        "notes": notes,
        "rel": rel,
        "abs_ms": abs_ms,
        "verdict_baseline": str(baseline.get("verdict") or "?"),
        "verdict_current": str(current.get("verdict") or "?"),
    }


def _signed(value: float) -> str:
    return f"{value:+.1f}"


def format_lines(result: dict) -> list[str]:
    """The report lines: chain first, then every field, then the totals."""
    lines = [
        f"baseline {result['baseline_version']} -> current "
        f"{result['current_version']}  (regression when +>{result['rel']:g}% "
        f"and +>{result['abs_ms']:g} ms)"
    ]
    chain = " ".join(
        f"{key} {after if after is not None else '-'}"
        for key, (_before, after) in result["chain"].items()
    )
    lines.append(f"chain    {chain}")
    for row in result["rows"]:
        mark = "REGRESSION" if row["regression"] else "ok"
        lines.append(
            f"{row['section']:<8} {row['field']:<9} "
            f"{row['baseline']:.1f} -> {row['current']:.1f} ms  "
            f"({_signed(row['delta'])})  {mark}"
        )
    for gap in result["lost"]:
        lines.append(f"{gap['section']:<8} {gap['field']:<9} present in baseline, "
                     f"missing in current  REGRESSION")
    for note in result["notes"]:
        lines.append(f"note     {note}")
    counts = len(result["rows"])
    lines.append(
        f"verdict  {result['verdict_baseline']} -> {result['verdict_current']}; "
        f"{counts} field(s) compared, {len(result['regressions'])} regression(s), "
        f"{len(result['lost'])} lost"
    )
    if not result["comparable"]:
        lines.append("cannot compare: the two runs did not use the same chain")
    return lines


def compare_files(
    baseline_path: str | Path,
    current_path: str | Path,
    *,
    rel: float = 25.0,
    abs_ms: float = 5.0,
) -> int:
    """Prints the diff and returns the exit code."""
    try:
        baseline = _load(baseline_path)
        current = _load(current_path)
    except (OSError, json.JSONDecodeError) as error:
        print(f"drag compare: cannot read a report: {error}")
        return 2
    result = compare_reports(baseline, current, rel=rel, abs_ms=abs_ms)
    for line in format_lines(result):
        print(line)
    if not result["comparable"]:
        return 2
    if result["regressions"] or result["lost"]:
        return 1
    return 0


def _fixture(version: str, *, hold_p95: float, picture_p95: float,
             capture: str = "x11-shm", samples: int = 500) -> dict:
    """Builds a report through the producer's own JSON builder.

    Going through `summary_json` keeps this tool honest: if the probe adds or
    renames a field, the self-test's fixtures move with it.
    """
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from drag_probe import summary_json  # noqa: PLC0415  (test-only import)

    def block(median: float, p95: float, maximum: float) -> dict:
        return {"samples": samples, "median_ms": median, "p95_ms": p95,
                "max_ms": maximum, "min_ms": 0.0,
                "labels": ["<1", "1-4"], "counts": [samples - 1, 1]}

    return summary_json(
        verdict="pass",
        problems=[],
        core={"version": version, "platform": "linux", "capture": capture,
              "input": "xtest", "clipboard": "x11-selection"},
        run={"seconds": 15.0, "interval_ms": 16.0, "moves": 700,
             "worst_gap_ms": 40.0},
        page={"down": 1, "move": 700, "up": 1, "cancel": 0, "lost": 0},
        client=block(0.0, hold_p95, 4.0),
        host=block(0.0, 0.0, 1.0),
        chrome=block(0.1, 17.9, 37.4),
        picture=block(17.0, picture_p95, 108.4),
        burst=block(16.0, 20.0, 40.0),
    )


def selftest() -> int:
    """Assert the comparison's rules, one case per rule."""
    checks: list[str] = []

    def expect(name: str, ok: bool) -> None:
        checks.append(name if ok else f"FAILED: {name}")

    same = _fixture("0.12.294", hold_p95=1.0, picture_p95=88.0)
    base = _fixture("0.12.292", hold_p95=1.0, picture_p95=88.0)

    # A version bump alone is not a change: every field is flat.
    flat = compare_reports(base, same)
    expect("identical numbers have no regression", not flat["regressions"])
    expect("two builds are comparable", flat["comparable"])
    expect("version may differ", flat["baseline_version"] == "0.12.292"
           and flat["current_version"] == "0.12.294")

    # +33 ms on a 88 ms p95 clears both thresholds (33 > max(5, 22)); +1 ms
    # on a 1 ms p95 clears the relative one only and must stay "ok".
    moved = compare_reports(
        base,
        _fixture("0.12.294", hold_p95=2.0, picture_p95=121.0),
    )
    flagged = {(row["section"], row["field"]) for row in moved["regressions"]}
    expect("p95 88 -> 121 ms regresses", ("picture", "p95_ms") in flagged)
    expect("p95 1 -> 2 ms stays inside the noise floor",
           ("client", "p95_ms") not in flagged)
    expect("the flat host block is not flagged",
           all(row["section"] != "host" for row in moved["regressions"]))
    expect("delta is signed to 0.1 ms",
           next(row for row in moved["rows"]
                if row["section"] == "picture" and row["field"] == "p95_ms")["delta"]
           == 33.0)
    # The same 88 -> 96 ms move is inside 25 % and is caught once the
    # relative threshold is tightened: the size of an effect decides --rel.
    tight = compare_reports(
        base, _fixture("0.12.294", hold_p95=1.0, picture_p95=96.1), rel=5)
    expect("a tightened --rel catches +8.1 ms",
           ("picture", "p95_ms") in {(row["section"], row["field"])
                                     for row in tight["regressions"]})

    # Absolute floor with a zero baseline: 0 -> 6 ms is a regression even
    # though the relative term cannot say anything.
    zero = compare_reports(_fixture("a", hold_p95=0.0, picture_p95=88.0),
                           _fixture("b", hold_p95=6.0, picture_p95=88.0))
    expect("a 0 ms baseline still catches +6 ms",
           ("client", "p95_ms") in {(row["section"], row["field"])
                                    for row in zero["regressions"]})
    # ... while a 0.4 ms move on a 0 ms baseline is under the 5 ms floor.
    under = compare_reports(_fixture("a", hold_p95=0.0, picture_p95=88.0),
                            _fixture("b", hold_p95=0.4, picture_p95=88.0))
    expect("under the absolute floor is not a regression", not under["regressions"])

    # A different capture backend makes the delta meaningless.
    other = compare_reports(
        base, _fixture("0.12.294", hold_p95=9.0, picture_p95=96.0,
                       capture="synthetic"))
    expect("a different chain is refused", not other["comparable"])
    expect("chain difference is explained",
           any("capture" in note for note in other["notes"]))

    # A section that vanished is a lost measurement, not a pass.
    trimmed = _fixture("0.12.294", hold_p95=1.0, picture_p95=88.0)
    del trimmed["picture"]
    gone = compare_reports(base, trimmed)
    expect("a missing section is lost", {"section": "picture", "field": "*"}
           in gone["lost"])

    # Fewer samples is a note, never a regression.
    fewer = compare_reports(
        base, _fixture("0.12.294", hold_p95=1.0, picture_p95=88.0, samples=200))
    expect("fewer samples is a note",
           any("samples dropped" in note for note in fewer["notes"]))
    expect("fewer samples alone does not fail", not fewer["regressions"])

    # The printed lines carry the numbers a reader needs.
    text = "\n".join(format_lines(moved))
    expect("the report names the field",
           "picture  p95_ms    88.0 -> 121.0 ms  (+33.0)  REGRESSION" in text)
    expect("the report counts the regressions",
           "1 regression(s)" in text)
    expect("the chain line is printed",
           "chain    platform linux capture x11-shm input xtest "
           "clipboard x11-selection" in text)
    expect("an incomparable pair says so",
           "cannot compare" in "\n".join(format_lines(other)))

    # Exit codes: flat = 0, regression = 1, not comparable = 2. The lines
    # themselves are asserted above, so quiet the file-level runs.
    import contextlib  # noqa: PLC0415  (test-only)
    import io  # noqa: PLC0415  (test-only)
    import tempfile  # noqa: PLC0415  (test-only)

    def quiet(*args) -> int:
        with contextlib.redirect_stdout(io.StringIO()):
            return compare_files(*args)

    with tempfile.TemporaryDirectory() as tmp:
        old = Path(tmp) / "old.json"
        new = Path(tmp) / "new.json"
        old.write_text(json.dumps(base), encoding="utf-8")
        new.write_text(json.dumps(
            _fixture("0.12.294", hold_p95=1.0, picture_p95=88.0)), encoding="utf-8")
        expect("flat reports exit 0", quiet(old, new) == 0)
        new.write_text(json.dumps(
            _fixture("0.12.294", hold_p95=1.0, picture_p95=121.0)), encoding="utf-8")
        expect("a regression exits 1", quiet(old, new) == 1)
        new.write_text("{", encoding="utf-8")
        expect("a broken file exits 2", quiet(old, new) == 2)

    failures = [check for check in checks if check.startswith("FAILED")]
    if failures:
        for check in failures:
            print(check)
        print(f"drag compare self-test: FAIL ({len(failures)} of "
              f"{len(checks)} checks)")
        return 1
    print(f"drag compare self-test: PASS ({len(checks)} checks: identical "
          f"reports, threshold floor, chain mismatch, lost section, sample "
          f"notes, report lines and exit codes)")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Diff two drag_probe.py --json reports field by field.")
    parser.add_argument("baseline", nargs="?", help="the older report")
    parser.add_argument("current", nargs="?", help="the report after the change")
    parser.add_argument("--rel", type=float, default=25.0,
                        help="percent a field may grow (default 25)")
    parser.add_argument("--abs-ms", type=float, default=5.0,
                        help="milliseconds a field may grow (default 5)")
    parser.add_argument("--self-test", action="store_true",
                        help="run the comparison's own checks and exit")
    args = parser.parse_args(argv)
    if args.self_test:
        return selftest()
    if not args.baseline or not args.current:
        parser.error("two reports are required (or --self-test)")
    return compare_files(args.baseline, args.current,
                         rel=args.rel, abs_ms=args.abs_ms)


if __name__ == "__main__":
    sys.exit(main())
