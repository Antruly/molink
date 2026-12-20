#!/usr/bin/env python3
"""One host copy of a picture that also carries text: one message, both formats.

Two cores share one X11 selection, the way two applications share a desktop.
The "aux" core plays the application that copies (a picture plus its text, the
shape a document copy has), the "host" core watches the same selection and
hands the copy to a viewer. What the probe checks:

* the announce that carries the picture carries the text too (the text read
  used to be fired asynchronously, so the message always went out without it);
* no plain-text message arrives after the picture (that follow-up cleared the
  picture at the receiver);
* a real re-copy of the same text, made later, still travels -- the stand-down
  is bounded, not a permanent content filter;
* `/api/stats` counts the copy in `images_announced` / `images_with_text`, and a
  second picture copied while only a pull-less viewer is connected lands in
  `images_unrouted` without moving the text totals.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It still reads the host diagnostic log for the carrier the
session actually used, prints `  transport websocket|webtransport` in the
summary and fails when the log recorded no session at all -- a report that
does not say which path it exercised cannot be read as coverage of either.

Run with /usr/bin/python3 (it has websockets).
"""

import argparse
import asyncio
import base64
import json
import os
import signal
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

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above

PNG_1x1 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAF"
    "AAH/q842iQAAAABJRU5ErkJggg==")

# A second, visibly different picture: the unrouted phase copies it so a
# backend that skips an identical image cannot hide the counter behind a
# dedupe we are not testing here.
PNG_2x2 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEUlEQVR42mP4z8AA"
    "RAxg8j8AG/ID/Y4I1K8AAAAASUVORK5CYII=")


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


async def open_viewer(port, name, pull=True, token_override=None):
    device = http_json(port, "/api/device")
    token = token_override or device["code"]["value"]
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
            "html_len": len(data.get("html") or ""),
            "image": (data.get("image") or {}).get("size"),
            "files": len(data.get("files") or []),
        })
    return found


def copy_picture(port, workdir, png, text):
    """Have the aux core put one picture (plus its text) on the selection.

    That is the shape a document copy has: the picture and its text are one
    copy, so the host has to announce them together.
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
    staged = http_json(port, "/api/clipboard-stage",
                       {"name": "probe.png", "size": len(png)},
                       client_token=client, bearer=session)
    http_post_bytes(port, f"/api/clipboard-stage/{staged['id']}?offset=0",
                    png, client_token=client, bearer=session)
    return http_json(port, "/api/clipboard-image-apply",
                     {"ids": [staged["id"]], "text": text},
                     client_token=client, bearer=session)


def stats_clipboard(port):
    """The `/api/stats` clipboard block: what the panel prints as totals."""
    device = http_json(port, "/api/device")
    return http_json(port, "/api/stats", bearer=device["token"])["clipboard"]


def transport_problem(carrier):
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect; expected websocket or "
        "webtransport)"
    )


def selftest() -> int:
    """The carrier reading, on synthetic host log lines (no core)."""
    failures = []
    ws_only = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    with_wt = ws_only + [
        "2026-12-20T08:00:00.200+08:00 INFO session.connect peer=webtransport "
        "port=0 proto=webtransport path=direct",
    ]
    checks = [
        ("WebSocket-only log",
         session_transport(ws_only) == "websocket"),
        ("log with a WebTransport session.connect",
         session_transport(with_wt) == "webtransport"),
        ("a recorded carrier is accepted",
         transport_problem("websocket") is None
         and transport_problem("webtransport") is None),
        ("a missing carrier is refused",
         transport_problem(None) is not None),
        ("an unknown carrier is refused",
         transport_problem("unknown") is not None),
    ]
    with tempfile.TemporaryDirectory(prefix="clipboard-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        checks.append(("a log without session lines has no carrier",
                       not host_session_seen(empty)))
        checks.append(("a log with a session.connect has a carrier",
                       host_session_seen(seen)))
    for name, passed in checks:
        if not passed:
            failures.append(name)
    if failures:
        for failure in failures:
            print(f"SELF-TEST FAILED: {failure}")
        return 1
    print(f"clipboard probe self-test: {len(checks)} checks passed")
    return 0


async def main_async(args):
    workdir = args.workdir
    os.makedirs(workdir, exist_ok=True)
    host, host_log = start_core(args.core, args.host_port, workdir, args.display)
    aux, aux_log = start_core(args.core, args.aux_port, workdir, args.display)
    failures = []
    try:
        wait_healthz(args.host_port)
        wait_healthz(args.aux_port)
        viewer, welcome = await open_viewer(args.host_port, "image-text-probe")
        print("welcome channels:", json.dumps(welcome.get("channels"),
                                             ensure_ascii=False))
        await drain(viewer, 1.5)

        applied = copy_picture(args.aux_port, workdir, PNG_1x1, args.text)
        print("aux copied a picture with text:",
              json.dumps(applied, ensure_ascii=False))

        image_phase = await collect(viewer, args.collect)
        for item in image_phase:
            print("clipboard-sync:", json.dumps(
                {"text": item["text"], "html_len": item["html_len"],
                 "image": item["image"], "files": item["files"]},
                ensure_ascii=False))
        images = [m for m in image_phase if m["image"]]
        if len(images) != 1:
            failures.append(f"expected one picture announce, saw {len(images)}")
        else:
            picture = images[0]
            if picture["text"] != args.text:
                failures.append(
                    "the picture announce must carry the copy's text "
                    f"(got {picture['text']!r})")
            later_text = [m for m in image_phase
                          if not m["image"] and m["text"] == args.text
                          and m["at"] > picture["at"]]
            if later_text:
                failures.append("a plain-text message arrived after the "
                                "picture and would clear it")

        # The stand-down is bounded: the same text copied again later is a new
        # copy and has to reach the viewer.
        await asyncio.sleep(args.recopy_gap)
        aux_ws, _ = await open_viewer(args.aux_port, "image-text-probe-aux",
                                      pull=False)
        try:
            await aux_ws.send(json.dumps({"type": "clipboard",
                                          "action": "set",
                                          "text": args.text, "html": ""}))
            recopy = await collect(viewer, args.recopy_wait)
        finally:
            await aux_ws.close()
        for item in recopy:
            print("re-copy:", json.dumps({"text": item["text"],
                                          "image": item["image"]},
                                         ensure_ascii=False))
        if not any(m["text"] == args.text and not m["image"] for m in recopy):
            failures.append("a re-copy of the same text did not travel")

        # The totals must say the same thing as the messages just observed:
        # one picture was offered, it carried the copy's text, and a
        # pull-capable viewer was connected, so nothing was unrouted.
        stats_pull = stats_clipboard(args.host_port)
        print("stats clipboard:", json.dumps(stats_pull, ensure_ascii=False))
        if stats_pull.get("images_announced", 0) < 1:
            failures.append("the picture copy is not counted in "
                            "images_announced")
        if stats_pull.get("images_with_text", 0) < 1:
            failures.append("the picture copy is not counted in "
                            "images_with_text")
        if stats_pull.get("images_unrouted", 0) != 0:
            failures.append("a picture that reached a pull-capable viewer is "
                            "counted as unrouted")
        await viewer.close()

        # A viewer that is connected, authenticated and on the clipboard
        # channel but cannot pull receives no picture at all. Only
        # `images_unrouted` says so; the text totals keep looking healthy.
        idle_viewer, _ = await open_viewer(args.host_port, "image-text-no-pull",
                                           pull=False)
        try:
            copy_picture(args.aux_port, workdir, PNG_2x2,
                         args.text + " (no pull)")
            await drain(idle_viewer, 3.0)
            stats_no_pull = stats_clipboard(args.host_port)
            print("stats clipboard (no pull):",
                  json.dumps(stats_no_pull, ensure_ascii=False))
            if stats_no_pull.get("images_announced", 0) != \
                    stats_pull.get("images_announced", 0) + 1:
                failures.append("the picture copied for a pull-less viewer is "
                                "not counted as announced")
            if stats_no_pull.get("images_unrouted", 0) != \
                    stats_pull.get("images_unrouted", 0) + 1:
                failures.append("a viewer without the pull path did not land "
                                "in images_unrouted")
            if stats_no_pull.get("announced_unrouted", 0) != \
                    stats_pull.get("announced_unrouted", 0):
                failures.append("the picture moved the text routing totals")
        finally:
            await idle_viewer.close()
    finally:
        for proc, log in ((host, host_log), (aux, aux_log)):
            try:
                proc.send_signal(signal.SIGTERM)
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
            log.close()

    host_logs = Path(workdir) / f"logs-{args.host_port}"
    carrier = (session_transport(host_log_lines(host_logs))
               if host_session_seen(host_logs) else None)
    print(f"  transport {carrier or 'unknown'}")
    problem = transport_problem(carrier)
    if problem:
        failures.append(problem)

    if failures:
        for item in failures:
            print("FAIL:", item)
        return 1
    print(f"ok: carrier recorded: {carrier}")
    print("PASS one picture announce carries the text, no clearing "
          "follow-up, and a later re-copy still travels")
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", help="path to molink-core")
    parser.add_argument("--workdir")
    parser.add_argument("--display", default=os.environ.get("DISPLAY", ":6"))
    parser.add_argument("--host-port", type=int, default=40761)
    parser.add_argument("--aux-port", type=int, default=40762)
    parser.add_argument("--text", default="IMG-TEXT probe")
    parser.add_argument("--collect", type=float, default=4.0)
    parser.add_argument("--recopy-gap", type=float, default=2.5)
    parser.add_argument("--recopy-wait", type=float, default=5.0)
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading on synthetic host logs, no core")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.core or not args.workdir:
        parser.error("--core and --workdir are required unless --self-test is given")
    return asyncio.run(main_async(args))


if __name__ == "__main__":
    sys.exit(main())
