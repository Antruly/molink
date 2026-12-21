#!/usr/bin/env python3
"""Copying the same file list twice must reach the viewer twice.

Two cores share one X11 selection, the way two applications share a desktop.
The "aux" core plays the application that copies a file list (text/uri-list on
the selection), the "host" core watches the same selection and hands the copy
to a viewer. What the probe checks:

* the host announces the file list once (one `clipboard-sync` carrying both
  entries), so the baseline is a real announce and not an empty screen;
* after the user copies that same list again, the viewer gets a second
  announce. The list's signature (its paths) is identical, so a host that
  treats the signature as "content unchanged, do not send" stays silent
  forever -- the platform selection serial names the copy, and a re-copy is a
  new copy. The re-copy stages the entries over their own paths (`replace`) so
  no path is ever missing while the new copy lands; deleting them first let a
  host poll see one entry and announce that shorter list.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. Run with /usr/bin/python3 (it has websockets).
"""

import argparse
import asyncio
import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")


def http_json(port, path, payload=None, client_token=None, bearer=None):
    headers = {}
    data = None
    if payload is not None:
        data = json.dumps(payload).encode()
        headers["Content-Type"] = "application/json"
    if client_token:
        headers["X-MoLink-Client"] = client_token
    if bearer:
        headers["Authorization"] = f"Bearer {bearer}"
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data,
                                 headers=headers)
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode())


def http_post_bytes(port, path, blob, client_token=None, bearer=None):
    headers = {"Content-Type": "application/octet-stream"}
    if client_token:
        headers["X-MoLink-Client"] = client_token
    if bearer:
        headers["Authorization"] = f"Bearer {bearer}"
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=blob,
                                 headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode())


def read_text(path):
    with open(path, "r", encoding="utf-8") as handle:
        return handle.read().strip()


def wait_healthz(port, seconds=20.0):
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            return http_json(port, "/healthz")
        except Exception:
            time.sleep(0.2)
    raise RuntimeError(f"core on {port} never answered /healthz")


def start_core(core, port, workdir, display):
    cfg = os.path.join(workdir, f"cfg-{port}")
    os.makedirs(cfg, exist_ok=True)
    settings = os.path.join(cfg, "settings")
    if not os.path.exists(settings):
        with open(settings, "w", encoding="utf-8") as handle:
            handle.write("allow_remote_access=1\ndiag_logs_enabled=1\n")
    env = dict(os.environ)
    logs = os.path.join(workdir, f"logs-{port}")
    os.makedirs(logs, exist_ok=True)
    env["MOLINK_CONFIG_DIR"] = cfg
    env["MOLINK_DIAG_LOG_DIR"] = logs
    env["DISPLAY"] = display
    env["XDG_SESSION_TYPE"] = "x11"
    env.pop("WAYLAND_DISPLAY", None)
    log = open(os.path.join(workdir, f"core-{port}.log"), "wb")
    proc = subprocess.Popen(
        [core, "--host", "127.0.0.1", "--port", str(port),
         "--no-capture", "--no-input"],
        env=env, stdout=log, stderr=subprocess.STDOUT)
    return proc, log


async def open_viewer(port, name, pull=True):
    device = http_json(port, "/api/device")
    token = device["code"]["value"]
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    ws = await websockets.connect(url, max_size=None, open_timeout=10)
    hello = {"type": "hello", "name": name, "intent": "desktop",
             "capabilities": {"channels": ["video", "clipboard"]}}
    if pull:
        hello["clipboard_pull"] = True
    await ws.send(json.dumps(hello))
    while True:
        message = await asyncio.wait_for(ws.recv(), timeout=10)
        if isinstance(message, (bytes, bytearray)):
            continue
        data = json.loads(message)
        if data.get("type") == "welcome":
            return ws, data
        if data.get("type") == "error":
            await ws.close()
            raise RuntimeError(f"{data.get('code')}: {data.get('message')}")


async def drain(ws, seconds):
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            await asyncio.wait_for(ws.recv(), timeout=0.4)
        except asyncio.TimeoutError:
            pass


async def collect(ws, seconds):
    found = []
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            message = await asyncio.wait_for(ws.recv(), timeout=0.5)
        except asyncio.TimeoutError:
            continue
        if isinstance(message, (bytes, bytearray)):
            continue
        data = json.loads(message)
        if data.get("type") != "clipboard-sync":
            continue
        found.append({
            "at": time.time(),
            "text": data.get("text"),
            "files": len(data.get("files") or []),
            "names": [entry.get("name") for entry in data.get("files") or []],
        })
    return found


def apply_files(port, workdir, entries, replace=False):
    """Stage and put one file list on the aux core's clipboard.

    Returns the host-side paths the list now names, in order. That is the
    signature the host sees on the selection (text/uri-list), so the caller can
    copy the same list again by putting the same paths back. With `replace`
    each entry is staged under the exact path the previous copy used and
    renamed over it, so the paths never stop existing.
    """
    client = read_text(os.path.join(workdir, f"cfg-{port}", "client_token"))
    device = http_json(port, "/api/device", client_token=client)
    login = urllib.request.Request(
        f"http://127.0.0.1:{port}/api/login", data=b"{}", method="POST",
        headers={"Content-Type": "application/json",
                 "X-MoLink-Client": client,
                 "Authorization": f"Bearer {device['code']['value']}"})
    with urllib.request.urlopen(login, timeout=10) as resp:
        session = json.loads(resp.read().decode())["session_token"]
    ids = []
    paths = []
    for name, blob in entries:
        request = {"name": name, "size": len(blob)}
        if replace:
            request["replace"] = True
        staged = http_json(port, "/api/clipboard-stage", request,
                           client_token=client, bearer=session)
        http_post_bytes(port, f"/api/clipboard-stage/{staged['id']}?offset=0",
                        blob, client_token=client, bearer=session)
        ids.append(staged["id"])
        paths.append(staged["path"])
    applied = http_json(port, "/api/clipboard-apply", {"ids": ids},
                        client_token=client, bearer=session)
    if not applied.get("ok"):
        raise RuntimeError(f"aux refused the file list: {applied}")
    return paths


def verdict(messages, expected, label):
    """Why this phase is not the one list announce we expect, or None."""
    files = [m for m in messages if m["files"]]
    if len(files) != 1:
        return f"{label}: expected one file-list announce, saw {len(files)}"
    if files[0]["files"] != expected:
        return (f"{label}: the announce named {files[0]['files']} entries, "
                f"expected {expected}")
    return None


def selftest() -> int:
    """The verdict, on synthetic clipboard-sync messages (no core)."""
    ok = [{"at": 1.0, "text": None, "files": 2, "names": ["a.txt", "b.txt"]}]
    two = ok + [{"at": 2.0, "text": None, "files": 2, "names": ["a.txt", "b.txt"]}]
    none = [{"at": 1.0, "text": "x", "files": 0, "names": []}]
    checks = [
        ("one announce of two entries is accepted",
         verdict(ok, 2, "phase") is None),
        ("a silent phase is refused", verdict(none, 2, "phase") is not None),
        ("two announces are refused", verdict(two, 2, "phase") is not None),
        ("the wrong entry count is refused", verdict(ok, 3, "phase") is not None),
        ("the label names the phase",
         "re-copy" in (verdict(two, 2, "re-copy") or "")),
    ]
    failures = [name for name, passed in checks if not passed]
    if failures:
        for failure in failures:
            print(f"SELF-TEST FAILED: {failure}")
        return 1
    print(f"clipboard files re-copy self-test: {len(checks)} checks passed")
    return 0


async def main_async(args):
    workdir = args.workdir
    os.makedirs(workdir, exist_ok=True)
    host, host_log = start_core(args.core, args.host_port, workdir, args.display)
    aux, aux_log = start_core(args.core, args.aux_port, workdir, args.display)
    failures = []
    entries = [("alpha.txt", b"alpha\n"), ("beta.txt", b"beta\n")]
    try:
        health = wait_healthz(args.host_port)
        wait_healthz(args.aux_port)
        backend = (health.get("services") or {}).get("clipboard")
        print("clipboard backend:", backend)
        if backend != "x11-selection":
            raise RuntimeError(
                f"this probe needs the X11 selection clipboard, got {backend!r}")
        viewer, welcome = await open_viewer(args.host_port, "files-probe")
        print("welcome channels:", json.dumps(welcome.get("channels"),
                                             ensure_ascii=False))
        await drain(viewer, 1.5)

        paths = apply_files(args.aux_port, workdir, entries, replace=True)
        print("aux copied file list:", json.dumps(paths, ensure_ascii=False))
        first = await collect(viewer, args.collect)
        for item in first:
            print("first copy:", json.dumps(item, ensure_ascii=False))
        problem = verdict(first, len(entries), "first copy")
        if problem:
            failures.append(problem)

        # The same list again: put the same paths back on the selection. The
        # aux core numbers a second file with the same name, so the re-copy
        # asks the stage to replace each entry in place: the paths never stop
        # existing, and the host's 800 ms poll can never catch a list with one
        # entry missing (which it would rightly announce as a shorter list).
        await asyncio.sleep(args.recopy_gap)
        again = apply_files(args.aux_port, workdir, entries, replace=True)
        print("aux copied the same list again:",
              json.dumps(again, ensure_ascii=False))
        if again != paths:
            failures.append("the second copy did not name the same paths "
                            f"({again!r} != {paths!r})")
        second = await collect(viewer, args.recopy_wait)
        for item in second:
            print("re-copy:", json.dumps(item, ensure_ascii=False))
        problem = verdict(second, len(entries), "re-copy")
        if problem:
            failures.append(problem)
        await viewer.close()
    finally:
        for proc in (host, aux):
            try:
                proc.terminate()
                proc.wait(timeout=10)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        host_log.close()
        aux_log.close()

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        print("CLIPBOARD FILES RE-COPY PROBE: FAIL")
        return 1
    print("CLIPBOARD FILES RE-COPY PROBE: PASS")
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--workdir", default="")
    parser.add_argument("--display", default=os.environ.get("DISPLAY", ":99"))
    parser.add_argument("--host-port", type=int, default=28611)
    parser.add_argument("--aux-port", type=int, default=28612)
    parser.add_argument("--collect", type=float, default=4.0)
    parser.add_argument("--recopy-gap", type=float, default=3.0)
    parser.add_argument("--recopy-wait", type=float, default=4.0)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.workdir:
        args.workdir = tempfile.mkdtemp(prefix="clipboard-files-")
    return asyncio.run(main_async(args))


if __name__ == "__main__":
    sys.exit(main())
