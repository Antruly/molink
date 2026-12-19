#!/usr/bin/env python3
"""Browser download acceptance: a remote file lands on the viewer's disk intact.

`docs/browser-download.md` was measured by hand: 400 MB and 2 GB files
downloaded from a LAN address over the `blob` path, sha256 identical to the
source. Nothing in CI watched that path afterwards -- the functional suite has
no download leg, and the manual run is not a regression test. This probe turns
the same flow into one command:

  1. start an isolated molink-core with a generated file in a workdir;
  2. open the real web client in headless Chrome at the host's LAN address
     (plain http, so `window.isSecureContext === false` and the page must take
     the `blob` sink, the only one an http LAN viewer gets -- see
     `downloadSinkFor()` in `frontend/src/lib/download-state.ts`), pinning the
     page language to zh-CN so the labels the probe presses do not depend on
     the runner's locale;
  3. pass the access gate with the long-term code, connect to this host,
     open the file panel and the listed directory;
  4. press the row's download button, wait until the transfer finishes and
     press the row's Save button with a real mouse click, so Chrome saves the
     Blob through the page's `<a download>`;
  5. compare the saved file with the source byte-for-byte (size + sha256) and
     read the page's own diagnostic ring (`molink.diag.v1`) for the
     `download.start` / `download.done` lines: the sink must be `blob` and
     `wrote` must equal the file size.

The verdict is built from the saved bytes and those diagnostic entries, never
from what the page says about itself. `--json` writes the numbers as one
object. `--self-test` runs the verdict on synthetic facts (no host, no
browser) and the functional job runs it before the real download.

The page is opened over a LAN http origin on purpose, so it is not a secure
context and has no WebTransport API: this job covers the compatibility
WebSocket path. The probe reads the host diagnostic log for the carrier the
session actually used, prints it in the summary and writes it to the report
and JSON `transport` field, so the report never has to assume either path.

The default file is 8 MiB: enough to exercise the chunked pull loop, progress
logging and the Blob assembly, small enough for every PR. `--bytes` raises it
for a manual large-file run.

`--restart-at BYTES` turns the same page into the reconnect-resume acceptance:
once the page's own `download.progress` passes that offset, the probe stops
the host and starts it again on the same port and config directory, so the
page loses its socket mid-transfer without reloading. It must reconnect with
the stored session token, log `download.resume attempt=.. offset=..`, and the
restarted host must seek to that same offset (`file.resume ... offset=..`);
the saved file still has to match the source byte for byte. A resume that
quietly started over at 0 would fail the offset check even with a matching
final hash. Run it with a larger `--bytes`: the transfer must not finish in
the polling gap before the restart.

Requirements: Chrome/Chromium, and a non-loopback IPv4 address on this host
(the probe reads `/api/device`). No desktop session is needed: the host is
started with `--no-capture --no-input --no-clipboard`.

Usage:
  python3 tools/download_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/download_probe.py --core ... --json /tmp/download.json
  python3 tools/download_probe.py --core ... --bytes 134217728 \\
      --restart-at 33554432 --timeout 120
  python3 tools/download_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("download_probe needs the 'websockets' package (pip install websockets)")

from drag_probe import (  # noqa: E402 - sys.path above
    Cdp,
    Core,
    find_chrome,
    session_transport,
    wait_for,
)

DEFAULT_CODE = "dlprobe0c0ffee5a5a5a5a5a5a5a5a5"
DEFAULT_BYTES = 8 * 1024 * 1024
FILE_NAME = "probe-download.bin"

# The gate, then the connect shortcut. Same selectors the other probes use:
# React omits `type=text`, and the connect form is the one with the password
# field. The LAN page shows the gate first, which replaces the connect form.
GATE_JS = r"""
(() => {
  const code = document.querySelector('input[type=password]');
  if (!code) return 'no-gate';
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set;
  setter.call(code, %s);
  code.dispatchEvent(new Event('input', { bubbles: true }));
  const form = code.closest('form') || document;
  const button = form.querySelector('button[type=submit]')
    || form.querySelector('button.btn-primary');
  if (!button || button.disabled) return 'no-gate-button';
  button.click();
  return 'submitted';
})()
"""

CONNECT_LOCAL_JS = r"""
(() => {
  const labels = ['远程本机', 'Control this machine'];
  const button = [...document.querySelectorAll('button')]
    .find((b) => labels.includes((b.textContent || '').trim()));
  if (!button) return 'no-local-button';
  button.click();
  return 'clicked';
})()
"""

OPEN_FILE_PANEL_JS = r"""
(() => {
  let menu = document.querySelector('button[aria-label="文件"]');
  if (!menu) {
    const quick = document.querySelector('button[aria-label="快捷操作"]');
    if (!quick) return 'no-quick-actions';
    quick.click();
  }
  return 'opened';
})()
"""

CLICK_FILE_JS = r"""
(() => {
  const button = document.querySelector('button[aria-label="文件"]');
  if (!button) return 'no-file-button';
  button.click();
  return 'clicked';
})()
"""

BROWSE_JS = r"""
(() => {
  const input = [...document.querySelectorAll('input')]
    .find((i) => (i.placeholder || '').includes('/var/log'));
  if (!input) return 'no-path-field';
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set;
  setter.call(input, %s);
  input.dispatchEvent(new Event('input', { bubbles: true }));
  input.dispatchEvent(new Event('change', { bubbles: true }));
  const browse = [...document.querySelectorAll('button')]
    .find((b) => ['浏览', 'Browse'].includes((b.innerText || '').trim())
      && !b.disabled);
  if (!browse) return 'no-browse-button';
  browse.click();
  return 'browsing';
})()
"""

# Row buttons carry aria-label="下载"; pick the one whose row names the file,
# without the row also naming another file (the remote list shows both).
DOWNLOAD_ROW_JS = r"""
(() => {
  const name = %s;
  const buttons = [...document.querySelectorAll('button[aria-label="下载"], button[aria-label="Download"]')];
  for (const button of buttons) {
    let node = button.parentElement;
    let text = '';
    for (let i = 0; i < 5 && node; i += 1) {
      text = node.innerText || '';
      if (text.includes(name)) break;
      node = node.parentElement;
    }
    if (!node || !text.includes(name)) continue;
    // The row may be a container holding the whole list; require it to name
    // only this file among the listed ones.
    const others = [...document.querySelectorAll('button[aria-label="下载"], button[aria-label="Download"]')]
      .filter((b) => b !== button && node.contains(b));
    if (others.length > 0) continue;
    const r = button.getBoundingClientRect();
    return { x: r.x + r.width / 2, y: r.y + r.height / 2,
             found: true, rows: buttons.length };
  }
  return { found: false, rows: buttons.length,
           text: (document.body.innerText || '').slice(0, 300) };
})()
"""

SAVE_STATE_JS = r"""
(() => {
  const text = document.body.innerText || '';
  const save = [...document.querySelectorAll('button')]
    .find((b) => (b.innerText || '').trim() === '保存' && !b.disabled);
  const result = {
    save: false, x: 0, y: 0,
    done: /已完成/.test(text),
    summary: text.includes('成功 1'),
    failed: /失败 [1-9]/.test(text) || /下载失败|传输失败|保存失败/.test(text),
    tail: text.slice(-260),
  };
  if (save) {
    const r = save.getBoundingClientRect();
    result.save = true;
    result.x = r.x + r.width / 2;
    result.y = r.y + r.height / 2;
  }
  return result;
})()
"""

DIAG_JS = r"""
(() => {
  try {
    const raw = localStorage.getItem('molink.diag.v1');
    if (!raw) return [];
    return JSON.parse(raw);
  } catch (error) {
    return [];
  }
})()
"""


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def write_source_file(path: Path, size: int, seed: int = 0x6D6F6C69) -> None:
    """Deterministic pseudo-random bytes, so a rerun compares the same hash."""
    path.write_bytes(random.Random(seed).randbytes(size))


def download_entries(entries: list[dict], event: str) -> list[dict]:
    return [e for e in entries if isinstance(e, dict) and e.get("ev") == event]


def host_transport(logs: Path) -> str:
    """The carrier the page's session used, read from every host log.

    The page connects over a LAN http origin, which is not a secure context
    and therefore has no WebTransport API, so it stays on the compatibility
    WebSocket. A restart run writes more than one log file; read them all so
    the answer follows the session that actually carried the transfer.
    """
    lines: list[str] = []
    for path in sorted(logs.glob("molink-*.log"),
                       key=lambda p: p.stat().st_mtime):
        lines.extend(path.read_text(encoding="utf-8",
                                    errors="replace").splitlines())
    return session_transport(lines)


def judge(facts: dict) -> tuple[bool, list[str]]:
    """The acceptance decision, from the saved bytes and the page's diag log."""
    problems: list[str] = []
    transport = facts.get("transport")
    if transport not in ("websocket", "webtransport"):
        problems.append(
            "no transport carrier was recorded "
            "(expected websocket or webtransport)"
        )
    if facts.get("insecure_context") is not True:
        problems.append(
            "the page was a secure context, so this run did not exercise the "
            "blob path (serve it over a LAN address, not localhost)"
        )
    if facts.get("picker_available") is not False:
        problems.append("showSaveFilePicker was exposed on the http LAN page")
    if not facts.get("save_button"):
        problems.append("the download never reached the Save button state")
    if not facts.get("summary_ok"):
        problems.append("the transfer summary did not report 成功 1 / 失败 0")
    if facts.get("failed"):
        problems.append("the page reported a failed transfer")
    expected = facts.get("expected_bytes") or 0
    saved = facts.get("saved_bytes")
    if saved is None:
        problems.append("no file reached the browser's download directory")
    elif saved != expected:
        problems.append(
            f"saved file is {saved} bytes, expected {expected}"
        )
    elif facts.get("sha_match") is not True:
        problems.append("the saved file's sha256 differs from the source")
    start = facts.get("diag_start") or {}
    if start.get("mode") != "blob":
        problems.append(
            f"download.start named mode={start.get('mode')!r}, expected 'blob'"
        )
    done = facts.get("diag_done") or {}
    if done.get("wrote") != expected:
        problems.append(
            f"download.done wrote={done.get('wrote')!r}, expected {expected}"
        )
    if facts.get("diag_progress", 0) < 1:
        problems.append("no download.progress line was recorded")
    if facts.get("restart_at"):
        # Reconnect-resume run: the page had to come back without a reload
        # and ask for the rest of the file from where it stopped.
        if not facts.get("restart_happened"):
            problems.append(
                "the host was never restarted mid-transfer (raise --bytes or "
                "lower --restart-at)"
            )
        resume = facts.get("diag_resume") or {}
        offset = resume.get("offset")
        if not isinstance(offset, (int, float)) or offset <= 0:
            problems.append(
                f"no download.resume line with an offset was recorded "
                f"(offset={offset!r})"
            )
        host_offsets = facts.get("host_resume_offsets") or []
        if not host_offsets:
            problems.append("the restarted host logged no file.resume line")
        elif isinstance(offset, (int, float)) and offset not in host_offsets:
            problems.append(
                f"the host resumed at {host_offsets}, the page asked for "
                f"offset={offset}"
            )
        if not facts.get("host_resume_auth"):
            problems.append(
                "the reconnected session did not authenticate with the stored "
                "token (no session.auth method=resume ok=1 line)"
            )
    return (not problems), problems


def summary_lines(facts: dict, ok: bool, problems: list[str]) -> list[str]:
    lines = [
        "browser download acceptance",
        f"  browser  isSecureContext="
        f"{str(not facts.get('insecure_context')).lower()}"
        f" showSaveFilePicker={str(facts.get('picker_available')).lower()}",
        f"  transport {facts.get('transport')}",
        f"  panel    {facts.get('rows', 0)} file row(s), {FILE_NAME} listed"
        if facts.get("rows") is not None else "  panel    not opened",
        f"  transfer {facts.get('bytes', 0)} bytes in {facts.get('seconds', 0):.1f}s",
        f"  save     button={str(facts.get('save_button')).lower()}"
        f" summary={str(facts.get('summary_ok')).lower()}",
        f"  file     saved={facts.get('saved_bytes')} bytes"
        f" sha256_match={str(facts.get('sha_match')).lower()}",
        f"  diag     download.start mode={facts.get('diag_start', {}).get('mode')}"
        f" download.progress x{facts.get('diag_progress', 0)}"
        f" download.done wrote={facts.get('diag_done', {}).get('wrote')}",
    ]
    if facts.get("restart_at"):
        resume = facts.get("diag_resume") or {}
        lines.append(
            f"  resume   host restarted at received={facts.get('restart_received')}"
            f" bytes; page download.resume offset={resume.get('offset')}"
            f" attempt={resume.get('attempt')}; host file.resume offsets="
            f"{facts.get('host_resume_offsets')}"
            f" auth_method_resume="
            f"{str(bool(facts.get('host_resume_auth'))).lower()}"
        )
    for line in (facts.get("diag_msgs") or []):
        lines.append(f"  log      {line}")
    if ok:
        if facts.get("restart_at"):
            offset = (facts.get("diag_resume") or {}).get("offset")
            lines.append("PASS: the restarted host resumed at offset "
                         f"{offset}, the saved file matches the source and "
                         "the page logged the blob sink")
        else:
            lines.append("PASS: the saved file matches the source and the page "
                         "logged the blob sink")
    else:
        for problem in problems:
            lines.append(f"DOWNLOAD PROBE FAILED: {problem}")
    return lines


def selftest() -> int:
    base = {
        "transport": "websocket",
        "insecure_context": True,
        "picker_available": False,
        "save_button": True,
        "summary_ok": True,
        "failed": False,
        "expected_bytes": 1024,
        "saved_bytes": 1024,
        "sha_match": True,
        "diag_start": {"ev": "download.start", "mode": "blob",
                       "msg": "mode=blob name=x size=1024"},
        "diag_progress": 3,
        "diag_done": {"ev": "download.done", "wrote": 1024,
                      "msg": "wrote=1024 ms=50"},
        "diag_msgs": [],
    }
    failures: list[str] = []
    ok, problems = judge(base)
    if not ok:
        failures.append(f"good facts rejected: {problems}")
    bad_cases = [
        ("carrier missing", {"transport": None}, "carrier was recorded"),
        ("secure context", {"insecure_context": False, "picker_available": True},
         "did not exercise the blob path"),
        ("save never appeared", {"save_button": False}, "Save button"),
        ("short file", {"saved_bytes": 1000}, "saved file is 1000 bytes"),
        ("hash differs", {"sha_match": False}, "sha256 differs"),
        ("wrong sink", {"diag_start": {"mode": "chunk"}}, "mode='chunk'"),
        ("wrong wrote", {"diag_done": {"wrote": 900}}, "wrote=900"),
        ("no progress", {"diag_progress": 0}, "download.progress"),
        ("failed flag", {"failed": True}, "failed transfer"),
    ]
    for name, override, needle in bad_cases:
        facts = dict(base)
        facts.update(override)
        good, problems = judge(facts)
        if good:
            failures.append(f"{name}: accepted")
        elif not any(needle in p for p in problems):
            failures.append(f"{name}: wrong problem: {problems}")
    resume_base = dict(base)
    resume_base.update(
        {
            "restart_at": 512,
            "restart_happened": True,
            "restart_received": 512,
            "diag_resume": {"attempt": 1, "offset": 768},
            "host_resume_offsets": [768],
            "host_resume_auth": True,
        }
    )
    ok, problems = judge(resume_base)
    if not ok:
        failures.append(f"good resume facts rejected: {problems}")
    resume_bad = [
        ("no restart", {"restart_happened": False}, "never restarted"),
        ("no page resume line", {"diag_resume": {}}, "download.resume"),
        ("resume from zero", {"diag_resume": {"attempt": 1, "offset": 0}},
         "offset=0"),
        ("no host resume log", {"host_resume_offsets": []}, "file.resume"),
        ("host resumed elsewhere",
         {"host_resume_offsets": [0], "diag_resume": {"offset": 768}},
         "host resumed at [0]"),
        ("session not resumed by token", {"host_resume_auth": False},
         "method=resume"),
    ]
    for name, override, needle in resume_bad:
        facts = dict(resume_base)
        facts.update(override)
        good, problems = judge(facts)
        if good:
            failures.append(f"{name}: accepted")
        elif not any(needle in p for p in problems):
            failures.append(f"{name}: wrong problem: {problems}")
    ws_only = [
        "2026-12-20T05:30:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "proto=websocket",
        "2026-12-20T05:30:00.100+08:00 INFO session.open peer=127.0.0.1 "
        "session_id=AAA",
    ]
    with_wt = ws_only + [
        "2026-12-20T05:30:00.200+08:00 INFO session.connect peer=webtransport "
        "proto=webtransport",
        "2026-12-20T05:30:00.300+08:00 INFO session.open peer=webtransport "
        "session_id=BBB",
    ]
    carrier_checks = [
        ("WebSocket-only log",
         session_transport(ws_only) == "websocket"),
        ("log with a WebTransport session.connect",
         session_transport(with_wt) == "webtransport"),
    ]
    for name, passed in carrier_checks:
        if not passed:
            failures.append(f"carrier misread from {name}")
    if failures:
        for failure in failures:
            print(f"SELF-TEST FAILED: {failure}")
        return 1
    total = (len(bad_cases) + len(resume_bad) + len(carrier_checks) + 2)
    print(f"download probe self-test: {total} checks passed")
    return 0


def lan_ipv4(port: int) -> str:
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/device",
                                timeout=5) as reply:
        device = json.loads(reply.read())
    for address in device.get("addresses") or []:
        if ":" in address or address.startswith("127."):
            continue
        return address
    sys.exit("the host published no LAN IPv4 address; "
             "the blob path needs a non-loopback URL")


def wait_for_download(directory: Path, name: str, timeout: float) -> Path | None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        partials = list(directory.glob("*.crdownload"))
        final = directory / name
        if final.exists() and final.stat().st_size > 0 and not partials:
            return final
        # Chrome may add " (1)" when an earlier attempt left a file behind.
        for candidate in directory.glob("*.bin"):
            if candidate.name == name or candidate.name.startswith(name + " ("):
                if candidate.stat().st_size > 0 and not partials:
                    return candidate
        time.sleep(0.1)
    return None


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-download-"))
    source_dir = workdir / "source"
    downloads = workdir / "downloads"
    source_dir.mkdir()
    downloads.mkdir()
    source = source_dir / FILE_NAME
    requested = max(1, args.bytes)
    write_source_file(source, requested)
    expected_hash = sha256_file(source)
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir,
                args.code, extra_args=["--no-capture", "--no-input",
                                       "--no-clipboard"])
    chrome = find_chrome(args.chrome)
    profile = workdir / "chrome-profile"
    chrome_proc = None
    facts: dict = {"expected_bytes": requested, "diag_msgs": [],
                   "bytes": requested}
    try:
        core.start(require_input=False)
        print(f"core ready  port={core.port}  input={core.ready.get('input')}")
        address = lan_ipv4(core.port)
        origin = f"http://{address}:{core.port}/"
        print(f"viewer url  {origin}")

        env = dict(os.environ)
        env["DISPLAY"] = env.get("DISPLAY", ":99")
        chrome_args = [
            chrome,
            "--headless=new",
            "--disable-gpu",
            "--no-sandbox",
            "--disable-dev-shm-usage",
            f"--window-size={args.width},{args.height}",
            "--remote-debugging-port=0",
            f"--user-data-dir={profile}",
        ]
        if args.lang:
            chrome_args.append(f"--lang={args.lang}")
        chrome_args.append("about:blank")
        chrome_proc = subprocess.Popen(
            chrome_args,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            return int(port_file.read_text().splitlines()[0])

        port = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{port}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                return None
            for target in targets:
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target
            return None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        behavior = await cdp.send(
            "Browser.setDownloadBehavior",
            {"behavior": "allow", "downloadPath": str(downloads),
             "eventsEnabled": False},
        )
        if behavior is None:
            await cdp.send("Page.setDownloadBehavior",
                           {"behavior": "allow",
                            "downloadPath": str(downloads)})
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "first page load", timeout=45,
        )
        # The client follows localStorage's language and otherwise takes the
        # browser's locale, which a CI runner leaves in English. Pin it so the
        # labels the probe presses (文件 / 浏览 / 下载 / 保存) and the strings it
        # reads (已完成, 成功 1) do not depend on the runner's locale.
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (error) { return false; } return true; })()"
        )
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete' &&"
                             " document.querySelector('input[type=password]')"
                             " !== null"),
            "access gate", timeout=45,
        )
        context = await cdp.eval(
            "({secure: window.isSecureContext,"
            " picker: typeof window.showSaveFilePicker})"
        )
        facts["insecure_context"] = context.get("secure") is False
        facts["picker_available"] = context.get("picker") != "undefined"
        print(f"gate   isSecureContext={str(context.get('secure')).lower()}"
              f" showSaveFilePicker={context.get('picker')}")

        submitted = await cdp.eval(GATE_JS % json.dumps(args.code))
        if submitted != "submitted":
            raise RuntimeError(f"the access gate did not accept the code: "
                               f"{submitted}")
        await wait_for(
            lambda: cdp.eval(
                "[...document.querySelectorAll('button')]"
                ".some((b) => (b.textContent || '').trim() === '远程本机')"
            ),
            "the home page after the gate", timeout=30,
        )
        print("gate   accepted the long-term code")

        clicked = await cdp.eval(CONNECT_LOCAL_JS)
        if clicked != "clicked":
            raise RuntimeError(f"could not connect to this host: {clicked}")
        await wait_for(
            lambda: cdp.eval(
                "document.querySelector('button[aria-label=\"快捷操作\"]')"
                " !== null || document.querySelector('canvas') !== null"
            ),
            "the session view", timeout=45,
        )

        await wait_for(
            lambda: cdp.eval(
                "(() => { const q = document.querySelector("
                "'button[aria-label=\"快捷操作\"]');"
                " if (!q) return false; q.click(); return true; })()"
            ),
            "the quick actions menu", timeout=10,
        )
        await wait_for(
            lambda: cdp.eval(
                "document.querySelector('button[aria-label=\"文件\"]') !== null"
            ),
            "the file toolbar button", timeout=10,
        )
        await cdp.eval(CLICK_FILE_JS)
        await wait_for(
            lambda: cdp.eval(
                "[...document.querySelectorAll('input')]"
                ".some((i) => (i.placeholder || '').includes('/var/log'))"
            ),
            "the remote path field", timeout=20,
        )

        browse = await cdp.eval(BROWSE_JS % json.dumps(str(source_dir)))
        if browse != "browsing":
            raise RuntimeError(f"could not open the remote directory: {browse}")
        await wait_for(
            lambda: cdp.eval(
                "(() => { const b = [...document.querySelectorAll("
                "'button[aria-label=\"下载\"]')].some((x) => { let n = x;"
                " for (let i = 0; i < 5 && n; i += 1) { if ((n.innerText||'')"
                ".includes(%s)) return true; n = n.parentElement; } return false; });"
                " return b; })()" % json.dumps(FILE_NAME)
            ),
            "the remote file row", timeout=20,
        )

        row = await cdp.eval(DOWNLOAD_ROW_JS % json.dumps(FILE_NAME))
        if not row.get("found"):
            raise RuntimeError(f"no download button for {FILE_NAME}: {row}")
        facts["rows"] = row.get("rows")
        print(f"panel  listed {row.get('rows')} file(s), pressing download on "
              f"{FILE_NAME}")
        await cdp.mouse("mousePressed", row["x"], row["y"], 1)
        await cdp.mouse("mouseReleased", row["x"], row["y"], 0)

        started = time.time()
        state = None
        restarted = False
        facts["restart_at"] = args.restart_at
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            if args.restart_at and not restarted:
                # Watch the page's own progress ring; once enough bytes have
                # arrived, pull the host out from under it. The transfer must
                # still be running, otherwise the restart proves nothing.
                seen = await cdp.eval(DIAG_JS) or []
                progress = download_entries(seen, "download.progress")
                received = max(
                    (int((e.get("data") or {}).get("received") or 0)
                     for e in progress), default=0)
                if received >= args.restart_at and received < requested:
                    facts["restart_received"] = received
                    facts["restart_happened"] = True
                    print(f"restart  stopping the host at received={received}"
                          f" bytes of {requested}")
                    core.stop()
                    core.start(require_input=False)
                    restarted = True
                    print(f"restart  host back on port {core.port}")
            state = await cdp.eval(SAVE_STATE_JS)
            if state.get("failed"):
                facts["failed"] = True
                break
            if state.get("save"):
                break
            if state.get("done") and not state.get("save"):
                # The transfer finished but only a picker strategy would leave
                # no Save button; give the panel one more poll before judging.
                pass
            await asyncio.sleep(0.2)
        if state is None or not state.get("save"):
            facts["save_button"] = False
            facts["summary_ok"] = bool(state and state.get("summary"))
            facts["panel_tail"] = (state or {}).get("tail", "")
            raise RuntimeError(f"the download never reached the Save button: "
                               f"{state}")
        facts["save_button"] = True
        facts["summary_ok"] = bool(state.get("summary"))
        facts["failed"] = bool(state.get("failed"))
        facts["seconds"] = time.time() - started
        print(f"transfer  finished in {facts['seconds']:.1f}s  "
              f"summary={'成功 1' in state.get('tail', '')}")
        if facts["failed"]:
            raise RuntimeError(f"the page reported a failed transfer: "
                               f"{state.get('tail')}")

        # A real mouse click on the Save button: Chrome only commits a Blob
        # download triggered inside a user gesture.
        await cdp.mouse("mousePressed", state["x"], state["y"], 1)
        await cdp.mouse("mouseReleased", state["x"], state["y"], 0)

        saved = None
        wait_deadline = time.time() + args.timeout
        while time.time() < wait_deadline:
            saved = wait_for_download(downloads, FILE_NAME, 1.0)
            if saved is not None:
                break
        if saved is None:
            files = [p.name for p in downloads.iterdir()]
            facts["saved_bytes"] = None
            raise RuntimeError(
                f"no file appeared in the download directory (contents: {files})"
            )
        facts["saved_bytes"] = saved.stat().st_size
        facts["sha_match"] = (
            sha256_file(saved) == expected_hash
            and facts["saved_bytes"] == requested
        )
        print(f"file   {saved.name} {facts['saved_bytes']} bytes"
              f" sha256={sha256_file(saved)}")

        # The page keeps its diag ring in localStorage; flush delay is 400 ms.
        await asyncio.sleep(1.0)
        entries = await cdp.eval(DIAG_JS) or []
        starts = download_entries(entries, "download.start")
        dones = download_entries(entries, "download.done")
        progress = download_entries(entries, "download.progress")
        facts["diag_start"] = (starts[-1].get("data") or {}) if starts else {}
        facts["diag_start"]["msg"] = starts[-1].get("msg") if starts else None
        facts["diag_done"] = (dones[-1].get("data") or {}) if dones else {}
        facts["diag_done"]["msg"] = dones[-1].get("msg") if dones else None
        facts["diag_progress"] = len(progress)
        for entry in entries:
            ev = entry.get("ev") or ""
            if ev.startswith("download."):
                facts["diag_msgs"].append(f"{ev}: {entry.get('msg')}")
        if args.restart_at:
            resumes = download_entries(entries, "download.resume")
            facts["diag_resume"] = (
                dict(resumes[-1].get("data") or {}) if resumes else {})
            facts["diag_resume"]["msg"] = (
                resumes[-1].get("msg") if resumes else None)
            # The restarted host logs `file.resume id=.. offset=.. session_id=..`
            # when a pull seeks and `session.auth ... method=resume` when the
            # page came back with the stored session token. The first instance
            # never resumed, so those lines came from the reconnect.
            host_resume: list[int] = []
            resume_auth = False
            for path in sorted(core.logs.glob("molink-*.log")):
                text = path.read_text(encoding="utf-8", errors="replace")
                for line in text.splitlines():
                    if " file.resume " in line:
                        hit = re.search(r"\boffset=(\d+)", line)
                        if hit:
                            host_resume.append(int(hit.group(1)))
                    elif (" session.auth " in line
                          and "method=resume" in line and "ok=1" in line):
                        resume_auth = True
            facts["host_resume_offsets"] = host_resume
            facts["host_resume_auth"] = resume_auth
        facts["transport"] = host_transport(core.logs)
        print(f"  transport {facts['transport']}", flush=True)
    finally:
        if chrome_proc is not None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        core.stop()
        if args.keep:
            print(f"kept {workdir}")
        else:
            shutil.rmtree(workdir, ignore_errors=True)

    ok, problems = judge(facts)
    for line in summary_lines(facts, ok, problems):
        print(line)
    if args.json:
        payload = {"verdict": "pass" if ok else "fail", "problems": problems,
                   "facts": facts, "source_sha256": expected_hash,
                   "transport": facts.get("transport")}
        Path(args.json).write_text(json.dumps(payload, indent=2, sort_keys=True),
                                   encoding="utf-8")
    return 0 if ok else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome")
    parser.add_argument("--code", default=DEFAULT_CODE)
    parser.add_argument("--bytes", type=int, default=DEFAULT_BYTES)
    parser.add_argument(
        "--restart-at", type=int, default=0,
        help="restart the host once the page reports this many bytes "
             "received, then require the download to resume from that offset")
    parser.add_argument("--timeout", type=float, default=60.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--lang")
    parser.add_argument("--json")
    parser.add_argument("--keep", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
