#!/usr/bin/env python3
"""The package-version gate must fail on a stale embedded version.

A gate that only ever sees a correct package cannot tell a working reader from
one that stopped parsing: the version-source gate missed a stale copy once and
the mistake only surfaced after the tag was pushed. Each case here builds a
package with a *wrong* version (and, for the release set, a missing asset) and
expects tools/check-package-versions.py to name it.

The fixtures are built here on purpose -- one tiny .deb through dpkg-deb, one
RPM header, one binary AndroidManifest -- so the readers are exercised against
every container CI will ever hand them.
"""

from __future__ import annotations

import importlib.util
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GATE = os.path.join(ROOT, "tools", "check-package-versions.py")


def load_gate():
    spec = importlib.util.spec_from_file_location("gate", GATE)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gate = load_gate()


# ------------------------------------------------------------------ fixtures


def make_deb(folder: str, version: str) -> str:
    root = os.path.join(folder, "debroot")
    os.makedirs(os.path.join(root, "DEBIAN"), exist_ok=True)
    with open(os.path.join(root, "DEBIAN", "control"), "w", encoding="utf-8") as f:
        f.write(
            "Package: molink\n"
            f"Version: {version}\n"
            "Architecture: amd64\n"
            "Maintainer: zhuweiye <61441059+Antruly@users.noreply.github.com>\n"
            "Description: fixture\n"
        )
    out = os.path.join(folder, f"molink_{version}_amd64.deb")
    subprocess.run(["dpkg-deb", "--build", "--root-owner-group", root, out],
                   check=True, capture_output=True)
    return out


def rpm_header(entries: list) -> bytes:
    """One RPM header: (tag, type, value) with string/int support."""
    index = b""
    store = b""
    for tag, typ, value in entries:
        offset = len(store)
        if typ == 6:
            encoded = value.encode("utf-8") + b"\x00"
        elif typ == 4:
            encoded = struct.pack(">i", value)
        else:  # pragma: no cover - fixtures only use 4 and 6
            raise AssertionError(typ)
        store += encoded
        index += struct.pack(">IIII", tag, typ, offset, 1)
    return (b"\x8e\xad\xe8\x01" + b"\x00" * 4 +
            struct.pack(">II", len(entries), len(store)) + index + store)


def make_rpm(folder: str, version: str) -> str:
    lead = b"\xed\xab\xee\xdb" + b"\x00" * 92
    signature = rpm_header([])
    padding = b"\x00" * ((8 - len(signature) % 8) % 8)
    main = rpm_header([
        (1000, 6, "molink"),
        (1001, 6, version),
        (1002, 6, "1"),
        (1022, 6, "x86_64"),
    ])
    out = os.path.join(folder, f"molink-{version}-1.x86_64.rpm")
    with open(out, "wb") as handle:
        handle.write(lead + signature + padding + main)
    return out


def axml_string_pool(strings: list) -> bytes:
    data = b""
    offsets = []
    for text in strings:
        offsets.append(len(data))
        data += struct.pack("<H", len(text)) + text.encode("utf-16-le") + b"\x00\x00"
    while len(data) % 4:
        data += b"\x00"
    header = struct.pack(
        "<HHIIIIII", 0x0001, 28, 28 + 4 * len(strings) + len(data),
        len(strings), 0, 0, 28 + 4 * len(strings), 0)
    packed = b"".join(struct.pack("<I", offset) for offset in offsets)
    return header + packed + data


def axml_start_element(name: int, attributes: list) -> bytes:
    """One <element> chunk; attributes are (name, raw, type, value)."""
    attribute_data = b""
    for attr_name, raw, dtype, value in attributes:
        # ns, name, rawValue, typedValue{size, res0, type, data}
        attribute_data += struct.pack("<IIIHBBI", 0xFFFFFFFF, attr_name, raw,
                                      8, 0, dtype, value)
    extension = struct.pack("<IIHHHHHH", 0xFFFFFFFF, name, 20, 20,
                            len(attributes), 0, 0, 0)
    body = extension + attribute_data
    size = 16 + len(body)  # chunk header + lineNumber/comment + body
    return struct.pack("<HHI", 0x0102, 16, size) + struct.pack(
        "<II", 0xFFFFFFFF, 0xFFFFFFFF) + body


def make_apk(folder: str, version_name: str, version_code: int) -> str:
    strings = ["manifest", "package", "com.molink.remote", "versionName",
               "versionCode", version_name]
    pool = axml_string_pool(strings)
    element = axml_start_element(0, [
        (1, 2, 0x03, 2),                 # package (string)
        (3, len(strings) - 1, 0x03, 0),  # versionName (string)
        (4, 0xFFFFFFFF, 0x10, version_code),  # versionCode (int)
    ])
    document = struct.pack("<HHI", 0x0003, 8, 8 + len(pool) + len(element))
    out = os.path.join(folder, f"moLink-{version_name}-android.apk")
    with zipfile.ZipFile(out, "w") as archive:
        archive.writestr("AndroidManifest.xml",
                         document + pool + element)
    return out


# -------------------------------------------------------------------- checks


def run_gate(args: list) -> tuple:
    result = subprocess.run([sys.executable, GATE] + args,
                            capture_output=True, text=True, check=False)
    return result.returncode, result.stdout + result.stderr


CASES = []


def case(fn):
    CASES.append(fn)
    return fn


@case
def rpm_header_roundtrip(folder: str) -> list:
    path = make_rpm(folder, "0.12.248")
    fields = gate.read_rpm(path)
    assert fields["Package"] == "molink", fields
    assert fields["Version"] == "0.12.248", fields
    assert fields["Architecture"] == "x86_64", fields
    return []


@case
def rpm_stale_version_fails(folder: str) -> list:
    path = make_rpm(folder, "0.12.247")
    code, output = run_gate(["--expected", "0.12.248", path])
    assert code == 1, output
    assert "FAIL" in output and "Version=0.12.247" in output, output
    return []


@case
def deb_version_is_read(folder: str) -> list:
    path = make_deb(folder, "0.12.248")
    fields = gate.read_deb(path)
    assert fields["Version"] == "0.12.248", fields
    code, output = run_gate(["--expected", "0.12.247", path])
    assert code == 1 and "FAIL" in output, output
    return []


@case
def apk_manifest_is_read(folder: str) -> list:
    path = make_apk(folder, "0.12.248", 1448)
    fields = gate.read_apk(path)
    assert fields["Package"] == "com.molink.remote", fields
    assert fields["Version"] == "0.12.248", fields
    assert fields["versionCode"] == 1448, fields
    code, output = run_gate(["--expected", "0.12.249", path])
    assert code == 1 and "FAIL" in output, output
    return []


@case
def truncated_container_is_an_error_not_a_pass(folder: str) -> list:
    broken = os.path.join(folder, "molink-0.12.248-1.x86_64.rpm")
    with open(broken, "wb") as handle:
        handle.write(b"\xed\xab\xee\xdb" + b"\x00" * 40)
    code, output = run_gate(["--expected", "0.12.248", broken])
    assert code == 1 and "FAIL" in output, output
    return []


RELEASE_NAMES = [
    "molink_0.12.248_amd64.deb", "molink-0.12.248-1.x86_64.rpm",
    "moLink-0.12.248-x86_64.AppImage", "moLink-0.12.248-android.apk",
    "moLink-0.12.248-native-setup-x64.exe",
    "moLink-0.12.248-native-setup-x86.exe",
    "moLink-0.12.248-native-portable-x64.exe",
    "moLink-0.12.248-native-portable-x86.zip",
    "moLink-0.12.248-setup-x64.exe",
    "moLink-0.12.248-portable-x64.exe",
    "moLinkHost-0.12.248-x64.exe",
    "moLinkHost-0.12.248-x86.exe",
]


def make_release_set(folder: str, name: str, with_macos: bool) -> str:
    """One release directory; the deb/rpm/apk carry a real embedded version."""
    out = os.path.join(folder, name)
    os.makedirs(out, exist_ok=True)
    source = os.path.join(folder, "source")
    os.makedirs(source, exist_ok=True)
    shutil.copy(make_deb(source, "0.12.248"), os.path.join(out, RELEASE_NAMES[0]))
    shutil.copy(make_rpm(source, "0.12.248"), os.path.join(out, RELEASE_NAMES[1]))
    shutil.copy(make_apk(source, "0.12.248", 1448),
                os.path.join(out, RELEASE_NAMES[3]))
    names = list(RELEASE_NAMES)
    if with_macos:
        names.append("moLink-0.12.248-macos-arm64.dmg")
    for asset in names:
        target = os.path.join(out, asset)
        if not os.path.exists(target):
            with open(target, "wb") as handle:
                handle.write(b"placeholder")
    return out


@case
def release_set_requires_every_asset(folder: str) -> list:
    complete = make_release_set(folder, "complete", with_macos=True)
    code, output = run_gate(["--expected", "0.12.248", "--dir", complete,
                             "--require-set", "--name-version"])
    assert code == 0, output

    # Dropping the APPIMAGE is exactly the "job silently produced nothing"
    # failure the release set exists for.
    missing = os.path.join(folder, "missing")
    os.makedirs(missing, exist_ok=True)
    for entry in os.listdir(complete):
        if entry.endswith(".AppImage"):
            continue
        shutil.copy(os.path.join(complete, entry), os.path.join(missing, entry))
    code, output = run_gate(["--expected", "0.12.248", "--dir", missing,
                             "--require-set"])
    assert code == 1, output
    assert "missing a .AppImage asset" in output, output
    return []


@case
def macos_dmg_is_required_unless_the_builder_was_skipped(folder: str) -> list:
    # docs/release-policy.md §3 lists a dmg; a macOS job that produced nothing
    # must be as red as a missing deb.
    without = make_release_set(folder, "without-macos", with_macos=False)
    code, output = run_gate(["--expected", "0.12.248", "--dir", without,
                             "--require-set"])
    assert code == 1, output
    assert "missing a .dmg asset" in output, output

    # SKIP_MACOS means the job never ran; the same directory is then complete,
    # and the skip is printed so the run log says why no dmg is expected.
    code, output = run_gate(["--expected", "0.12.248", "--dir", without,
                             "--require-set", "--skip-macos"])
    assert code == 0, output
    assert "note: macOS assets not required" in output, output

    # A dmg that is present while the builder is skipped is not an error.
    with_dmg = make_release_set(folder, "with-macos", with_macos=True)
    code, output = run_gate(["--expected", "0.12.248", "--dir", with_dmg,
                             "--require-set", "--skip-macos"])
    assert code == 0, output
    return []


def main() -> int:
    failures = 0
    for index, fn in enumerate(CASES, start=1):
        with tempfile.TemporaryDirectory(prefix=f"pkgver-{index}-") as folder:
            try:
                fn(folder)
                print(f"ok   {fn.__name__}")
            except AssertionError as error:
                failures += 1
                print(f"FAIL {fn.__name__}: {error}")
            except Exception as error:  # noqa: BLE001 - reported as a failure
                failures += 1
                print(f"FAIL {fn.__name__}: {error!r}")
    if failures:
        print(f"check-package-versions tests: {failures} failure(s)")
        return 1
    print(f"check-package-versions tests: {len(CASES)} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
