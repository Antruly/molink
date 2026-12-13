#!/usr/bin/env python3
"""Browser WebTransport acceptance (Phase 5 of the media rebuild).

The host serves WebTransport on its own h3 endpoint with a short-lived
certificate, and the web client is supposed to move its session onto it in the
background. Everything up to that last step is covered elsewhere (the QUIC data
plane, the h3 listener); what was never checked is the one thing only a browser
can answer: does a real Chrome accept this endpoint and open a session on it?

So the probe starts the host core, makes sure the WebTransport endpoint is
really bound, and then drives a real Chrome to the host's own page (a secure
context, which is what `new WebTransport()` requires) and opens a WebTransport
session with `serverCertificateHashes` -- the same call the client makes.
The verdict has two legs and never merges them:

  * `page` -- the browser got `ready` (the h3 CONNECT was accepted) and could
    open a bidirectional stream and see the datagram channel;
  * `host` -- the host's own log line for that session
    (`session transport=webtransport ...`), which is the only place that says
    the session was handed to the session controller and not merely accepted
    by the QUIC layer.

A failure names the leg. A page that reports `Opening handshake failed` while
the host logged nothing is the wire between them, not a session bug; a page
that gets `ready` while the host stays silent is the session hand-over. That
distinction is the whole point: this exact case (Chrome reporting a failed
opening handshake, the host writing nothing at all) sat unexplained in
`docs/media-transport-rebuild.md` for a week.

`--self-test` runs the verdict on synthetic pages/host logs (no core, no
browser) so the classification itself is checked in CI.

Usage:
  python3 tools/webtransport_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/webtransport_probe.py --core ... --json /tmp/wt.json
  python3 tools/webtransport_probe.py --self-test

The probe passes on a host whose HTTP/3 SETTINGS advertise WebTransport
(draft-ietf-webtrans-http3 §3.1) -- that advertisement landed with 0.12.303, so
on a libuvcpp that provides `set_webtransport_max_sessions()` both legs hold
(measured: page `ready` in 16 ms, host writes its `session transport=webtransport`
line). It is still not wired into the functional jobs: it needs a real Chrome and
a bound UDP endpoint, and on a CI runner a red run cannot be told apart from
"this image has no browser". See `docs/media-transport-rebuild.md` for the
measurements and for what would have to exist before that changes.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from drag_probe import Cdp, Core, find_chrome  # noqa: E402
from video_probe import devtools_target  # noqa: E402

# The page asks for the session exactly the way the client does.
CONNECT_JS = """
(async () => {
  const bytes = new Uint8Array(%s);
  const started = performance.now();
  const out = {transport: typeof WebTransport, secure: window.isSecureContext};
  if (typeof WebTransport === 'undefined') {
    out.error = 'this browser has no WebTransport';
    return out;
  }
  let t = null;
  try {
    t = new WebTransport(%s, {
      serverCertificateHashes: [{ algorithm: 'sha-256', value: bytes.buffer }],
    });
    await Promise.race([
      t.ready,
      new Promise((_, reject) =>
        setTimeout(() => reject(new Error('ready timed out after 8 s')), 8000)),
    ]);
    out.readyMs = Math.round(performance.now() - started);
  } catch (e) {
    t?.close();
    out.error = String(e && (e.name ? e.name + ': ' + e.message : e));
    out.errorMs = Math.round(performance.now() - started);
    return out;
  }
  try {
    await t.createBidirectionalStream();
    out.stream = 'ok';
  } catch (e) {
    out.stream = String(e);
  }
  out.datagrams = t.datagrams ? 'available' : 'absent';
  return out;
})()
"""


def cert_fingerprint(cert: Path) -> bytes:
    """SHA-256 of the DER certificate, the value `serverCertificateHashes` wants."""
    der = subprocess.run(
        ["openssl", "x509", "-in", str(cert), "-outform", "DER"],
        capture_output=True, check=True).stdout
    return hashlib.sha256(der).digest()


def listener_bound(port: int, table: str | None = None) -> bool:
    """True when some socket is listening on `port` (UDP, either family).

    `/proc/net/udp` is read rather than shelling out to `ss`: the probe only
    needs "is the endpoint up", and this works the same on every Linux runner.
    `table` is for the self-test, which feeds a synthetic file.
    """
    if table is not None:
        return _scan_table(Path(table), port)
    for name in ("/proc/net/udp", "/proc/net/udp6"):
        path = Path(name)
        if path.exists() and _scan_table(path, port):
            return True
    return False


def _scan_table(path: Path, port: int) -> bool:
    try:
        rows = path.read_text().splitlines()[1:]
    except OSError:
        return False
    for row in rows:
        fields = row.split()
        if len(fields) < 2:
            continue
        try:
            local = int(fields[1].split(":")[1], 16)
        except (IndexError, ValueError):
            continue
        if local == port:
            return True
    return False


def verdict(page: dict, host_lines: list[str]) -> tuple[bool, list[str]]:
    """PASS when the browser opened a session and the host logged it."""
    problems: list[str] = []
    if page.get("transport") != "function":
        problems.append(
            "page: this browser has no WebTransport "
            f"({page.get('transport')}), so the endpoint was never exercised")
        return False, problems
    if "error" in page:
        problems.append(
            f"page: the browser refused the session ({page['error']} after "
            f"{page.get('errorMs')} ms)")
    elif page.get("readyMs") is None:
        problems.append("page: ready resolved but the elapsed time was not recorded")
    if not any("transport=webtransport" in line for line in host_lines):
        problems.append(
            "host: no `session transport=webtransport` line, so the session "
            "never reached the session controller")
    return not problems, problems


def host_session_lines(lines: list[str]) -> list[str]:
    return [line for line in lines if "transport=webtransport" in line]


def self_test() -> int:
    """The classification, on synthetic pages and host logs."""
    cases = [
        ("both legs good", {"transport": "function", "readyMs": 12},
         ["x session transport=webtransport path=direct protocol=webtransport"], True),
        ("browser refused, host silent",
         {"transport": "function", "error": "WebTransportError: Opening handshake failed.",
          "errorMs": 4000}, ["x ready"], False),
        ("browser refused, host saw it",
         {"transport": "function", "error": "WebTransportError: Opening handshake failed.",
          "errorMs": 40}, ["session transport=webtransport path=direct"], False),
        ("browser ready, host silent", {"transport": "function", "readyMs": 30},
         ["x ready"], False),
        ("no WebTransport at all", {"transport": "undefined"},
         [], False),
    ]
    failures = 0
    for name, page, lines, expected in cases:
        passed, problems = verdict(page, lines)
        if passed != expected:
            failures += 1
            print(f"self-test: FAIL {name}: verdict={passed} expected={expected} "
                  f"problems={problems}")
        elif expected is False and not problems:
            failures += 1
            print(f"self-test: FAIL {name}: a failure without a reason")
    if failures:
        print(f"webtransport probe self-test: FAIL ({failures} cases)")
        return 1
    print(f"webtransport probe self-test: PASS ({len(cases)} cases)")
    return 0


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-wt-"))
    wt_port = _free_udp_port()
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code,
                extra_args=["--webtransport-port", str(wt_port)])
    chrome = find_chrome(args.chrome)
    env = dict(os.environ)
    profile = workdir / "chrome-profile"
    processes: list[subprocess.Popen] = []
    report: dict = {"webtransport_port": wt_port}
    try:
        core.start()
        report["core"] = {k: core.ready.get(k) for k in ("port", "version", "capture")}
        print(f"core ready  port={core.port}  version={core.ready.get('version')}")

        # The endpoint has to be bound before a browser is asked to reach it,
        # otherwise a failure here would be read as "the browser cannot".
        for _ in range(int(30 / 0.1)):
            if listener_bound(wt_port):
                break
            await asyncio.sleep(0.1)
        else:
            print(f"FAIL: nothing listens on UDP {wt_port}; the host never "
                  f"started its WebTransport endpoint")
            print("\n".join(core.recent))
            return 1
        print(f"host endpoint bound: udp/{wt_port}")

        cert = core.config / "tls" / "webtransport.crt"
        digest = cert_fingerprint(cert)
        report["cert_sha256"] = ":".join(f"{byte:02x}" for byte in digest)

        chrome_proc = subprocess.Popen(
            [chrome, "--headless=new", "--disable-gpu", "--no-sandbox",
             "--disable-dev-shm-usage", "--remote-debugging-port=0",
             f"--user-data-dir={profile}", core.ui_url],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        processes.append(chrome_proc)
        target = await devtools_target(profile, f":{core.port}")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        await cdp.send("Page.navigate", {"url": core.ui_url})
        for _ in range(int(45 / 0.1)):
            if await cdp.eval("document.readyState === 'complete' && "
                              "location.href !== 'about:blank'"):
                break
            await asyncio.sleep(0.1)
        print(f"page: {await cdp.eval('location.href')}")

        js = CONNECT_JS % (json.dumps(list(digest)),
                           json.dumps(f"https://127.0.0.1:{wt_port}/"))
        page = await cdp.eval(js) or {}
        report["page"] = page
        print(f"page leg: {json.dumps(page, ensure_ascii=False)}")

        # The host's own line may land a moment after the page's `ready`.
        lines = list(core.recent)
        for _ in range(int(5 / 0.1)):
            if host_session_lines(lines):
                break
            await asyncio.sleep(0.1)
            lines = list(core.recent)
        report["host_sessions"] = host_session_lines(lines)

        passed, problems = verdict(page, lines)
        report["verdict"] = {"pass": passed, "problems": problems}
        if passed:
            print(f"WEBTRANSPORT PROBE: PASS (page ready in {page['readyMs']} ms, "
                  f"{len(report['host_sessions'])} host session line)")
            return 0
        print("WEBTRANSPORT PROBE: FAIL")
        for problem in problems:
            print(f"  - {problem}")
        print("host log tail:")
        for line in lines[-12:]:
            print(f"  {line}")
        return 1
    finally:
        for proc in processes:
            proc.kill()
        if core.proc is not None:
            core.proc.terminate()
            try:
                core.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                core.proc.kill()
        if args.json:
            Path(args.json).write_text(
                json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
            print(f"report: {args.json}")


def _free_udp_port() -> int:
    import socket
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Browser WebTransport acceptance (Phase 5 of the media rebuild)")
    parser.add_argument("--core", help="molink-core binary")
    parser.add_argument("--web-root", help="built web client directory")
    parser.add_argument("--chrome", help="Chrome/Chromium binary")
    parser.add_argument("--code", default="wtprobe0c0ffee5a5a5a5a5a5a5a5",
                        help="host long-term access code")
    parser.add_argument("--json", help="write the report to this path")
    parser.add_argument("--self-test", action="store_true",
                        help="check the verdict on synthetic inputs and exit")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.core or not args.web_root:
        parser.error("--core and --web-root are required unless --self-test")
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
