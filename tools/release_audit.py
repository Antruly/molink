#!/usr/bin/env python3
"""Audit a published release from this machine: fetch, verify, read the versions.

`docs/release-policy.md` §3 tells you to re-check a release with
`gh release download` plus `tools/check-package-versions.py`. On a slow link
that first step is a trap: the mirror answers with a short body, `gh` writes it
out and exits 0, and the next command reports a truncated deb — which reads like
a broken package even though the published asset is fine (0.12.246 re-check).

This script downloads every asset of a tag the way it survives that: the size
and the `sha256:` digest GitHub records for each asset are the reference, a
partial file is resumed with `Range`, and a file that already matches on disk is
not fetched again. Only after the bytes are proven identical does it hand the
packages to `tools/check-package-versions.py`, which reads the version *inside*
the deb / rpm / APK.

Usage:
  tools/release_audit.py --version 0.12.246
  tools/release_audit.py --version 0.12.246 --dir /tmp/rel --check-internal
  tools/release_audit.py --version 0.12.246 --only '*.deb' --only '*.apk'
  tools/release_audit.py --version 0.12.246 --mirror ''      # direct GitHub

Exit status: 0 every asset matches the release, 1 a mismatch/failure, 2 usage or
metadata error. `--check-internal` failing is exit 1 as well.
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

API = "https://api.github.com"
# The default download host on this network; assets saturate without it.
DEFAULT_MIRROR = "https://ghfast.top"
CHUNK = 1 << 20


def log(line: str) -> None:
    print(line, flush=True)


def fetch_release(repo: str, tag: str) -> dict:
    """Release JSON for `tag`, through gh when it is logged in, else the API."""
    gh = shutil.which("gh")
    if gh:
        result = subprocess.run(
            [gh, "api", f"repos/{repo}/releases/tags/{tag}"],
            capture_output=True, text=True, check=False,
        )
        if result.returncode == 0:
            try:
                return json.loads(result.stdout)
            except json.JSONDecodeError:
                pass
    request = urllib.request.Request(
        f"{API}/repos/{repo}/releases/tags/{tag}",
        headers={"Accept": "application/vnd.github+json",
                 "User-Agent": "molink-release-audit"},
    )
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)


def sha256_of(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(CHUNK), b""):
            digest.update(block)
    return digest.hexdigest()


def expected_digest(asset: dict) -> str:
    """`sha256:<hex>` in the API, without the prefix; '' when GitHub has none."""
    digest = asset.get("digest") or ""
    if digest.startswith("sha256:"):
        return digest[len("sha256:"):]
    return ""


def download_url(repo: str, tag: str, asset: dict) -> str:
    name = urllib.parse.quote(asset["name"])
    return (asset.get("browser_download_url")
            or f"https://github.com/{repo}/releases/download/{tag}/{name}")


def with_mirror(url: str, mirror: str) -> str:
    if not mirror:
        return url
    return f"{mirror.rstrip('/')}/{url}"


def file_state(path: str, size: int, digest: str) -> str:
    """'ok' / 'partial' / 'wrong-size' / 'missing' / 'digest' for a local file."""
    if not os.path.exists(path):
        return "missing"
    actual = os.path.getsize(path)
    if actual != size:
        return "partial" if actual < size else "wrong-size"
    if digest and sha256_of(path) != digest:
        return "digest"
    return "ok"


def fetch(url: str, dest: str, size: int, attempts: int,
          pause: float = 1.0, restart: bool = False) -> None:
    """Download `url` to `dest`, resuming a short body up to `attempts` times.

    The mirror can end a response early without an error, so a single pass is
    not enough: every attempt resumes from the bytes already on disk, including
    a file an earlier `gh release download` left short. `restart` drops a file
    whose bytes are known to be wrong (same size, different digest) instead of
    appending to it. Nothing is trusted because of its name -- the caller
    compares size and digest afterwards.
    """
    if restart and os.path.exists(dest):
        os.remove(dest)
    for attempt in range(1, attempts + 1):
        have = os.path.getsize(dest) if os.path.exists(dest) else 0
        if have >= size:
            break
        headers = {"User-Agent": "molink-release-audit"}
        if have:
            headers["Range"] = f"bytes={have}-"
        request = urllib.request.Request(url, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                mode = "ab" if response.status == 206 else "wb"
                if mode == "wb":
                    have = 0
                with open(dest, mode) as out:
                    while True:
                        block = response.read(CHUNK)
                        if not block:
                            break
                        out.write(block)
        except (urllib.error.URLError, OSError) as error:
            log(f"     attempt {attempt}: {error}")
        got = os.path.getsize(dest) if os.path.exists(dest) else 0
        if got >= size:
            break
        if attempt < attempts:
            time.sleep(pause * attempt)
    if not os.path.exists(dest) or os.path.getsize(dest) < size:
        raise RuntimeError(
            f"still short after {attempts} attempts "
            f"({os.path.getsize(dest) if os.path.exists(dest) else 0}/{size} B)")


def audit(args) -> int:
    tag = args.version if args.version.startswith("v") else f"v{args.version}"
    version = tag[1:]
    try:
        release = fetch_release(args.repo, tag)
    except (urllib.error.URLError, OSError, ValueError) as error:
        log(f"release-audit: cannot read {args.repo} {tag}: {error}")
        return 2

    assets = [asset for asset in release.get("assets", [])
              if asset.get("state", "uploaded") == "uploaded"]
    if args.only:
        assets = [a for a in assets
                  if any(fnmatch.fnmatch(a["name"], pat) for pat in args.only)]
    if args.skip:
        assets = [a for a in assets
                  if not any(fnmatch.fnmatch(a["name"], pat) for pat in args.skip)]
    if not assets:
        log(f"release-audit: {tag} has no assets matching the filter")
        return 1

    os.makedirs(args.dir, exist_ok=True)
    log(f"release {tag}: {len(assets)} asset(s) into {args.dir}")
    failures = 0
    for asset in sorted(assets, key=lambda item: item["name"]):
        name, size = asset["name"], int(asset["size"])
        digest = expected_digest(asset)
        dest = os.path.join(args.dir, name)
        state = file_state(dest, size, digest)
        if state != "ok":
            url = with_mirror(download_url(args.repo, tag, asset), args.mirror)
            try:
                fetch(url, dest, size, args.attempts,
                      restart=state in ("digest", "wrong-size"))
            except RuntimeError as error:
                log(f"FAIL {name}: download {error}")
                failures += 1
                continue
        actual_size = os.path.getsize(dest)
        actual = sha256_of(dest)
        if actual_size != size:
            log(f"FAIL {name}: size {actual_size} != {size}")
            failures += 1
            continue
        if digest and actual != digest:
            log(f"FAIL {name}: sha256 {actual[:12]}… != {digest[:12]}…")
            failures += 1
            continue
        source = "cached" if state == "ok" else "fetched"
        mark = "" if digest else "  (no digest in the API)"
        log(f"ok   {name}  {size} B  sha256 {actual[:16]}…  [{source}]{mark}")

    if failures:
        log(f"release-audit: {failures} asset(s) failed")
        return 1
    log(f"release-audit: {len(assets)} asset(s) match {tag}")

    if args.check_internal:
        checker = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                               "check-package-versions.py")
        # Name the audited assets explicitly: `--dir` would also read whatever
        # else the folder holds (a download log, a stale asset of another tag)
        # and report it as a release problem.
        command = [sys.executable, checker, "--expected", version,
                   *[os.path.join(args.dir, asset["name"]) for asset in assets],
                   "--require-set", "--name-version"]
        if args.skip_macos:
            command.append("--skip-macos")
        result = subprocess.run(command, check=False)
        if result.returncode != 0:
            log("release-audit: package contents do not match the tag")
            return 1
        log("release-audit: package contents match the tag")
    return 0


def main(argv: list) -> int:
    parser = argparse.ArgumentParser(
        description="download and verify every asset of a release tag")
    parser.add_argument("--version", required=True,
                        help="tag to audit, with or without the leading 'v'")
    parser.add_argument("--repo", default="Antruly/molink")
    parser.add_argument("--dir", default=None,
                        help="where to keep the assets "
                             "(default build/release-assets/v<version>)")
    parser.add_argument("--mirror", default=DEFAULT_MIRROR,
                        help="prefix put in front of the download URL "
                             "(default the fast mirror; '' fetches directly)")
    parser.add_argument("--only", action="append", metavar="GLOB",
                        help="audit only matching assets (repeatable)")
    parser.add_argument("--skip", action="append", metavar="GLOB",
                        help="leave out matching assets (repeatable)")
    parser.add_argument("--attempts", type=int, default=4,
                        help="download attempts per asset when the body is short")
    parser.add_argument("--check-internal", action="store_true",
                        help="also read the version inside deb/rpm/APK")
    parser.add_argument("--skip-macos", action="store_true",
                        help="this release has no dmg (SKIP_MACOS)")
    args = parser.parse_args(argv)
    if args.dir is None:
        args.dir = os.path.join("build", "release-assets",
                                "v" + args.version.lstrip("v"))
    return audit(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
