#!/usr/bin/env python3
"""The release audit must survive a short body and must catch a wrong file.

The mirror used on this network ends responses early without an error, which is
exactly how a release re-check turned into a "corrupt deb" report. A gate that
only runs against a healthy server cannot prove the resume path, so the cases
here serve the same blob over a local HTTP server and cut the first response
short. A wrong-bytes case then proves the digest comparison is not decorative.
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import importlib.util
import io
import os
import shutil
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
AUDIT = os.path.join(ROOT, "tools", "release_audit.py")


def load_audit():
    spec = importlib.util.spec_from_file_location("release_audit", AUDIT)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


audit = load_audit()

PAYLOAD = bytes(range(256)) * 4096          # 1 MiB, so a cut body is obvious
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()
CUT_AT = 300 * 1024


class BlobHandler(http.server.BaseHTTPRequestHandler):
    """Serve PAYLOAD, honouring Range, cutting the first body short once."""

    cuts = 0
    requests: list = []

    def log_message(self, *args):    # keep the test output readable
        pass

    def do_GET(self):
        BlobHandler.requests.append(self.headers.get("Range"))
        start = 0
        header = self.headers.get("Range") or ""
        if header.startswith("bytes="):
            start = int(header[len("bytes="):].split("-")[0])
        body = PAYLOAD[start:]
        self.send_response(206 if start else 200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Accept-Ranges", "bytes")
        self.end_headers()
        if BlobHandler.cuts > 0:
            BlobHandler.cuts -= 1
            self.wfile.write(body[:CUT_AT])
            self.wfile.flush()
            self.close_connection = True
            return
        self.wfile.write(body)


def serve():
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), BlobHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server


def release_for(url: str, name: str = "asset.bin", digest: str = DIGEST):
    return {"assets": [{"name": name, "size": len(PAYLOAD),
                        "digest": f"sha256:{digest}",
                        "browser_download_url": url, "state": "uploaded"}]}


def make_args(directory: str, **overrides) -> argparse.Namespace:
    values = dict(version="v0.12.000", repo="local/test", dir=directory,
                  mirror="", only=None, skip=None, attempts=4,
                  check_internal=False, skip_macos=False)
    values.update(overrides)
    return argparse.Namespace(**values)


def case_resumes_after_a_short_body() -> None:
    server = serve()
    BlobHandler.cuts, BlobHandler.requests = 1, []
    url = f"http://127.0.0.1:{server.server_address[1]}/asset.bin"
    try:
        with tempfile.TemporaryDirectory() as directory:
            audit.fetch_release = lambda repo, tag: release_for(url)
            assert audit.audit(make_args(directory)) == 0, "resume should succeed"
            path = os.path.join(directory, "asset.bin")
            assert os.path.getsize(path) == len(PAYLOAD), "size after resume"
            assert audit.sha256_of(path) == DIGEST, "bytes after resume"
            ranges = [r for r in BlobHandler.requests if r]
            assert ranges and ranges[0].startswith("bytes="), (
                f"second request must resume, saw {BlobHandler.requests}")
            assert ", " not in ranges[0], "a mirror 200 would restart, not resume"
    finally:
        server.shutdown()


def case_cached_file_is_not_fetched_again() -> None:
    server = serve()
    BlobHandler.cuts, BlobHandler.requests = 0, []
    url = f"http://127.0.0.1:{server.server_address[1]}/asset.bin"
    try:
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "asset.bin")
            with open(path, "wb") as handle:
                handle.write(PAYLOAD)
            audit.fetch_release = lambda repo, tag: release_for(url)
            assert audit.audit(make_args(directory)) == 0, "cached file passes"
            assert not BlobHandler.requests, (
                f"a matching file must not be downloaded, saw {BlobHandler.requests}")
    finally:
        server.shutdown()


def case_wrong_bytes_are_reported() -> None:
    server = serve()
    BlobHandler.cuts, BlobHandler.requests = 0, []
    url = f"http://127.0.0.1:{server.server_address[1]}/asset.bin"
    try:
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "asset.bin")
            broken = bytearray(PAYLOAD)
            broken[1234] ^= 0xFF
            with open(path, "wb") as handle:
                handle.write(broken)
            assert audit.file_state(path, len(PAYLOAD), DIGEST) == "digest"
            audit.fetch_release = lambda repo, tag: release_for(url, digest="0" * 64)
            assert audit.audit(make_args(directory)) != 0, "wrong digest must fail"
            assert BlobHandler.requests, "the audit retried the wrong file"
    finally:
        server.shutdown()


def case_truncated_file_is_resumed_not_trusted() -> None:
    server = serve()
    BlobHandler.cuts, BlobHandler.requests = 0, []
    url = f"http://127.0.0.1:{server.server_address[1]}/asset.bin"
    try:
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "asset.bin")
            with open(path, "wb") as handle:
                handle.write(PAYLOAD[:100000])
            assert audit.file_state(path, len(PAYLOAD), DIGEST) == "partial"
            audit.fetch_release = lambda repo, tag: release_for(url)
            assert audit.audit(make_args(directory)) == 0, "partial file resumes"
            assert audit.sha256_of(path) == DIGEST, "resumed bytes"
            assert BlobHandler.requests and BlobHandler.requests[0].startswith(
                "bytes="), "resume must ask for the remainder"
    finally:
        server.shutdown()


def case_urls_and_digest_parsing() -> None:
    assert audit.expected_digest({"digest": "sha256:abc"}) == "abc"
    assert audit.expected_digest({"digest": None}) == ""
    assert audit.with_mirror("https://x/y", "https://m/") == "https://m/https://x/y"
    assert audit.with_mirror("https://x/y", "") == "https://x/y"
    assert audit.file_state("/nonexistent/file", 1, "") == "missing"


def case_filters_select_assets() -> None:
    server = serve()
    BlobHandler.cuts, BlobHandler.requests = 0, []
    url = f"http://127.0.0.1:{server.server_address[1]}/asset.bin"
    try:
        with tempfile.TemporaryDirectory() as directory:
            audit.fetch_release = lambda repo, tag: release_for(url)
            assert audit.audit(make_args(directory, only=["*.deb"])) != 0, (
                "a filter that matches nothing must fail")
            assert audit.audit(make_args(directory, only=["*.bin"])) == 0
            assert audit.audit(make_args(directory, skip=["*.bin"])) != 0
    finally:
        server.shutdown()


CASES = [
    case_resumes_after_a_short_body,
    case_cached_file_is_not_fetched_again,
    case_wrong_bytes_are_reported,
    case_truncated_file_is_resumed_not_trusted,
    case_urls_and_digest_parsing,
    case_filters_select_assets,
]


def main() -> int:
    failures = 0
    for case in CASES:
        try:
            case()
            print(f"ok   {case.__name__}")
        except AssertionError as error:
            failures += 1
            print(f"FAIL {case.__name__}: {error}")
        except Exception as error:  # noqa: BLE001 - reported as a failure
            failures += 1
            print(f"FAIL {case.__name__}: {error!r}")
    if failures:
        print(f"release-audit tests: {failures} failure(s)")
        return 1
    print(f"release-audit tests: {len(CASES)} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
