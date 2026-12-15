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
  is bounded, not a permanent content filter.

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
import time
import urllib.request

import websockets

PNG_1x1 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAF"
    "AAH/q842iQAAAABJRU5ErkJggg==")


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
    env["MOLINK_CONFIG_DIR"] = cfg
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

        aux_client = read_text(os.path.join(workdir, f"cfg-{args.aux_port}",
                                            "client_token"))
        aux_device = http_json(args.aux_port, "/api/device",
                               client_token=aux_client)
        login = urllib.request.Request(
            f"http://127.0.0.1:{args.aux_port}/api/login", data=b"{}",
            method="POST",
            headers={"Content-Type": "application/json",
                     "X-MoLink-Client": aux_client,
                     "Authorization": f"Bearer {aux_device['code']['value']}"})
        with urllib.request.urlopen(login, timeout=10) as resp:
            aux_session = json.loads(resp.read().decode())["session_token"]
        staged = http_json(args.aux_port, "/api/clipboard-stage",
                           {"name": "probe.png", "size": len(PNG_1x1)},
                           client_token=aux_client, bearer=aux_session)
        http_post_bytes(args.aux_port,
                        f"/api/clipboard-stage/{staged['id']}?offset=0",
                        PNG_1x1, client_token=aux_client, bearer=aux_session)
        applied = http_json(args.aux_port, "/api/clipboard-image-apply",
                            {"ids": [staged["id"]], "text": args.text},
                            client_token=aux_client, bearer=aux_session)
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
        await viewer.close()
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

    if failures:
        for item in failures:
            print("FAIL:", item)
        return 1
    print("PASS one picture announce carries the text, no clearing "
          "follow-up, and a later re-copy still travels")
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", required=True)
    parser.add_argument("--workdir", required=True)
    parser.add_argument("--display", default=os.environ.get("DISPLAY", ":6"))
    parser.add_argument("--host-port", type=int, default=40761)
    parser.add_argument("--aux-port", type=int, default=40762)
    parser.add_argument("--text", default="IMG-TEXT probe")
    parser.add_argument("--collect", type=float, default=4.0)
    parser.add_argument("--recopy-gap", type=float, default=2.5)
    parser.add_argument("--recopy-wait", type=float, default=5.0)
    args = parser.parse_args()
    return asyncio.run(main_async(args))


if __name__ == "__main__":
    sys.exit(main())
