#!/usr/bin/env python3
"""The version-source gate must reject every stale copy, not just run green.

A check that only ever sees a consistent tree cannot tell a working rule from a
regex that stopped matching -- the version gate missed frontend/package.json on
0.12.183 exactly that way, and the failure surfaced only when the release job
ran on the tag. Each case here breaks one copy in a scratch copy of the tree and
expects tools/check-version-sources.sh to name it.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GATE = os.path.join(ROOT, "tools", "check-version-sources.sh")

# path -> the text the failure has to mention
CASES = [
    ("frontend/package.json", "frontend/package.json"),
    ("shell/windows/ui_kit_demo.cpp", "kNativeVersion"),
    ("mobile/android/app/build.gradle.kts", "appVersionName"),
    ("mobile/android-native/app/build.gradle.kts", "mobile/android-native"),
    ("packaging/linux/build-deb.sh", "build-deb.sh"),
    ("packaging/linux/build-rpm.sh", "build-rpm.sh"),
    ("packaging/linux/build-appimage.sh", "build-appimage.sh"),
    ("packaging/macos/build-dmg.sh", "build-dmg.sh"),
    ("packaging/windows/installer.iss", "installer.iss"),
    ("packaging/windows/win7-x86-installer.iss", "win7-x86-installer.iss"),
    ("packaging/windows/host-only.iss", "host-only.iss"),
    ("packaging/windows/portable.nsi", "portable.nsi"),
    ("packaging/windows/build-win7-x86.ps1", "build-win7-x86.ps1"),
    ("packaging/windows/build-host-only.ps1", "build-host-only.ps1"),
    (".github/workflows/release-desktop.yml", "release-desktop"),
]

# Files the gate reads; a scratch tree needs all of them.
NEEDED = ["backend/src/version.h", "frontend/package.json",
          ".github/workflows/release-desktop.yml"] + [path for path, _ in CASES]

failures = 0


def check(ok: bool, what: str, detail: str = "") -> None:
    global failures
    if ok:
        print(f"ok   {what}")
    else:
        failures += 1
        print(f"FAIL {what}{': ' + detail if detail else ''}")


def run_gate(root: str, env_extra: dict[str, str] | None = None):
    env = dict(os.environ)
    env.pop("GITHUB_REF_TYPE", None)
    env.pop("GITHUB_REF_NAME", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(["bash", GATE, root], capture_output=True, text=True,
                          env=env)


def version_of(root: str) -> str:
    for line in open(os.path.join(root, "backend/src/version.h")):
        if line.startswith("#define MOLINK_VERSION"):
            return line.split('"')[1]
    raise SystemExit("version.h has no MOLINK_VERSION")


def main() -> int:
    scratch = tempfile.mkdtemp(prefix="molink-versions-")
    tree = os.path.join(scratch, "tree")
    try:
        for rel in NEEDED:
            dst = os.path.join(tree, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(os.path.join(ROOT, rel), dst)

        version = version_of(tree)
        result = run_gate(tree)
        check(result.returncode == 0, "a consistent tree passes",
              (result.stderr or result.stdout).strip()[-300:])
        check(f"version sources agree: {version}" in result.stdout,
              "the passing line names the version", result.stdout.strip()[-200:])

        for rel, token in CASES:
            path = os.path.join(tree, rel)
            original = open(path).read()
            open(path, "w").write(original.replace(version, "9.9.9"))
            try:
                result = run_gate(tree)
            finally:
                open(path, "w").write(original)
            detail = (result.stderr or result.stdout).strip().splitlines()
            ok = (result.returncode != 0
                  and token in "\n".join(detail)
                  and "version-mismatch" in "\n".join(detail))
            check(ok, f"a stale {rel} is rejected", detail[-1] if detail else "")

        result = run_gate(tree, {"GITHUB_REF_TYPE": "tag",
                                 "GITHUB_REF_NAME": f"v{version}"})
        check(result.returncode == 0, "the matching tag passes",
              (result.stderr or result.stdout).strip()[-200:])

        result = run_gate(tree, {"GITHUB_REF_TYPE": "tag",
                                 "GITHUB_REF_NAME": "v9.9.9"})
        check(result.returncode != 0
              and "does not match version" in (result.stderr or result.stdout),
              "a tag that disagrees with version.h is rejected",
              (result.stderr or result.stdout).strip()[-200:])
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    print(f"\n{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
