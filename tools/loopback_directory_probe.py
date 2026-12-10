#!/usr/bin/env python3
"""Issue #13 acceptance: a directory running on this same machine.

The reported setup runs `molink-server` and `molink-core` on one box and gives
the core the machine's public name. Consumer routers rarely hairpin their own
public address, so the core could never reach the directory it was hosting:
`/api/state` showed "no TLS session" forever even though the service was up.

The fix retries the same port on loopback once, after every resolved address
failed below TLS. This probe proves both halves with a real directory and a
real core:

  * positive: the directory is bound to 127.0.0.1 only, the core is pointed at
    a non-loopback address of this machine (so the published address really is
    unreachable), and registration still succeeds - the log must show the
    refused published address, the `stage=loopback` retry and a registration;
  * control: the same run with `MOLINK_DIRECTORY_LOOPBACK_RETRY=0` must not
    register, which shows the retry is what made the first run work rather
    than some other path.

    python3 tools/loopback_directory_probe.py \
        --core build/molink-core \
        --server /path/to/molink-server \
        --workdir /tmp/molink-directory-loopback
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import ssl
import subprocess
import sys
import time
import urllib.request

FAILURES: list[str] = []


def check(ok: bool, description: str) -> None:
    print(("ok: " if ok else "FAIL: ") + description)
    if not ok:
        FAILURES.append(description)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def lan_address() -> str:
    """A non-loopback address of this machine (no traffic is sent)."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        try:
            sock.connect(("192.0.2.1", 9))
            address = sock.getsockname()[0]
        except OSError:
            address = ""
    if not address or address.startswith("127."):
        raise RuntimeError("no non-loopback IPv4 address on this machine")
    return address


def make_certificate(workdir: str, address: str) -> tuple[str, str]:
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    san = f"DNS:molink.local,IP:{address},IP:127.0.0.1"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", key, "-out", cert, "-days", "2",
         "-subj", "/CN=molink.local", "-addext", "subjectAltName=" + san],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return cert, key


def wait_log(path: str, pattern: str, timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                if pattern in handle.read():
                    return True
        time.sleep(0.1)
    return False


def log_text(path: str) -> str:
    if not os.path.exists(path):
        return ""
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return handle.read()


def write_settings(directory: str, settings: dict[str, str]) -> str:
    config = os.path.join(directory, "config")
    os.makedirs(config, exist_ok=True)
    with open(os.path.join(config, "settings"), "w", encoding="ascii") as out:
        for key, value in settings.items():
            out.write(f"{key}={value}\n")
    return config


def start_core(core: str, workdir: str, port: int, config: str,
               extra_env: dict[str, str] | None = None) -> subprocess.Popen:
    env = dict(os.environ)
    env["MOLINK_CONFIG_DIR"] = config
    env["MOLINK_DIAG_LOG_DIR"] = os.path.join(workdir, "logs")
    env["MOLINK_STUN_HOST"] = "none"
    env["HOME"] = workdir
    env.update(extra_env or {})
    log = open(os.path.join(workdir, "core.log"), "wb")
    return subprocess.Popen(
        [core, "--port", str(port), "--no-capture", "--no-input",
         "--no-clipboard"],
        env=env, stdout=log, stderr=subprocess.STDOUT)


def core_healthy(port: int) -> bool:
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/healthz",
                                    timeout=2) as response:
            return response.status == 200
    except Exception:
        return False


def wait_healthy(port: int, timeout: float) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if core_healthy(port):
            return
        time.sleep(0.2)
    raise RuntimeError(f"the core never answered /healthz on port {port}")


def stop(process: subprocess.Popen | None) -> None:
    if process is None or process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()


def run_case(core: str, workdir: str, url: str, cert: str,
             extra_env: dict[str, str] | None) -> str:
    settings = {
        "server_enabled": "1",
        "server_url": url,
        "server_ca": cert,
        "discovery_enabled": "0",
        "allow_remote_access": "0",
    }
    config = write_settings(workdir, settings)
    port = free_port()
    process = start_core(core, workdir, port, config, extra_env)
    try:
        wait_healthy(port, 30)
        log_path = os.path.join(workdir, "core.log")
        registered = wait_log(log_path, "registered as", 25)
        time.sleep(2.5)  # let the first poll and keepalive land too
        return log_text(log_path) + ("\nregistered" if registered else "")
    finally:
        stop(process)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", required=True, help="path to molink-core")
    parser.add_argument("--server", required=True,
                        help="path to molink-server (the directory)")
    parser.add_argument("--workdir", required=True)
    args = parser.parse_args()

    if not os.path.isfile(args.core):
        print(f"FAIL: core not found: {args.core}", file=sys.stderr)
        return 2
    if not os.path.isfile(args.server):
        print(f"FAIL: directory server not found: {args.server}",
              file=sys.stderr)
        return 2

    for sub in ("server", "positive", "control"):
        os.makedirs(os.path.join(args.workdir, sub), exist_ok=True)

    address = lan_address()
    cert, key = make_certificate(args.workdir, address)
    directory_port = free_port()
    url = f"https://{address}:{directory_port}"
    print(f"directory bound to 127.0.0.1:{directory_port}, core configured "
          f"with {url}")

    server_dir = os.path.join(args.workdir, "server")
    server_log = open(os.path.join(server_dir, "server.log"), "wb")
    server = subprocess.Popen(
        [args.server, "--host", "127.0.0.1", "--port", str(directory_port),
         "--admin-port", "0", "--tls-cert", cert, "--tls-key", key,
         "--data-dir", os.path.join(server_dir, "data"), "--log-level", "info",
         "--print-ready", "--relay-tcp-port", "0", "--relay-quic-port", "0",
         "--relay-udp-port", "0", "--relay-http3-port", "0"],
        cwd=server_dir, stdout=server_log, stderr=subprocess.STDOUT)
    try:
        if not wait_log(os.path.join(server_dir, "server.log"),
                        '"event":"ready"', 30):
            print("FAIL: the directory never became ready", file=sys.stderr)
            return 2

        positive = run_case(args.core, os.path.join(args.workdir, "positive"),
                            url, cert, None)
        check(f"tcp_error=-111" in positive or "kind=refused" in positive,
              "the published address is refused (the no-hairpin condition)")
        check(f"stage=loopback retry=127.0.0.1 port={directory_port}"
              in positive,
              "the dial retries the same port on loopback")
        check("stage=tls dns=127.0.0.1 tls_ok" in positive,
              "TLS completes against the loopback address")
        check("registered as" in positive,
              "the host registers with the directory on this machine")

        control = run_case(args.core, os.path.join(args.workdir, "control"),
                           url, cert,
                           {"MOLINK_DIRECTORY_LOOPBACK_RETRY": "0"})
        check("stage=loopback" not in control,
              "MOLINK_DIRECTORY_LOOPBACK_RETRY=0 disables the retry")
        check("registered as" not in control,
              "without the retry the same setup cannot register")
        check("connection refused" in control,
              "the control still reports the real transport reason")
    finally:
        stop(server)

    print(f"{len(FAILURES)} failure(s)")
    return 0 if not FAILURES else 1


if __name__ == "__main__":
    sys.exit(main())
