#!/usr/bin/env python3
"""Assert the version *inside* a built package matches the release version.

The version-source gate (`tools/check-version-sources.sh`) proves the 16 copies
in the tree agree with `backend/src/version.h`. It cannot see what a packaging
script actually embedded: 0.12.183 shipped with `frontend/package.json` stale,
and a package built from a defaulted `VERSION=` would look identical from the
outside until someone installed it. This runs after the packages are built
(in each packaging job) and again over the whole release asset set, so a
mis-embedded version is a red build instead of a release nobody can trust.

Supported containers and the field read from each:

  .deb      control `Version` (through `dpkg-deb`, which handles xz/zstd)
  .rpm      RPM header `VERSION` (parsed here; CI has no `rpm` in every job)
  .apk      AndroidManifest `versionName` and `versionCode` (binary XML)

AppImages, Windows installers and zips carry no separate version field that is
cheap to read; their file names are checked instead, and the .deb/.rpm built
from the same `VERSION` variable is what proves the value.

Usage:
  tools/check-package-versions.py --expected 0.12.249 build/package/*.deb *.rpm
  tools/check-package-versions.py --expected 0.12.249 --dir artifacts --require-set
  tools/check-package-versions.py --expected 0.12.249 --dir artifacts \
      --require-set --skip-macos      # SKIP_MACOS: no dmg in this build
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import zipfile

# ---------------------------------------------------------------- containers


class PackageError(RuntimeError):
    """The file is not a readable package of the kind its extension claims."""


def read_deb(path: str) -> dict:
    tool = shutil.which("dpkg-deb")
    if tool is None:
        raise PackageError("dpkg-deb is not installed")
    fields: dict = {}
    for key in ("Package", "Version", "Architecture"):
        result = subprocess.run(
            [tool, "-f", path, key],
            capture_output=True, text=True, check=False,
        )
        if result.returncode != 0:
            raise PackageError(
                f"dpkg-deb: {result.stderr.strip() or result.returncode}")
        fields[key] = result.stdout.strip()
    return fields


def _header_fields(data: bytes, offset: int) -> tuple[dict, int]:
    """One RPM header (signature or main) -> its string/int tags and end."""
    if data[offset:offset + 3] != b"\x8e\xad\xe8":
        raise PackageError("not an RPM header")
    nindex, hsize = struct.unpack(">II", data[offset + 8:offset + 16])
    entries = data[offset + 16:offset + 16 + 16 * nindex]
    store = data[offset + 16 + 16 * nindex: offset + 16 + 16 * nindex + hsize]
    tags: dict = {}
    for index in range(nindex):
        tag, typ, toff, count = struct.unpack(
            ">IIII", entries[index * 16:(index + 1) * 16])
        if typ == 6:  # STRING
            end = store.find(b"\x00", toff)
            if end < 0:
                end = len(store)
            tags[tag] = store[toff:end].decode("utf-8", "replace")
        elif typ == 4:  # INT32
            if count >= 1 and toff + 4 <= len(store):
                tags[tag] = struct.unpack(">i", store[toff:toff + 4])[0]
    end = offset + 16 + 16 * nindex + hsize
    return tags, end


RPMTAG_NAME = 1000
RPMTAG_VERSION = 1001
RPMTAG_RELEASE = 1002
RPMTAG_ARCH = 1022


def read_rpm(path: str) -> dict:
    with open(path, "rb") as handle:
        data = handle.read()
    if len(data) < 96 or data[:4] != b"\xed\xab\xee\xdb":
        raise PackageError("not an RPM (bad lead)")
    # The signature header sits right after the 96-byte lead, then padding to
    # an 8-byte boundary, then the main header that carries the package tags.
    _, after_signature = _header_fields(data, 96)
    offset = (after_signature + 7) & ~7
    tags, _ = _header_fields(data, offset)
    return {
        "Package": tags.get(RPMTAG_NAME, ""),
        "Version": tags.get(RPMTAG_VERSION, ""),
        "Release": tags.get(RPMTAG_RELEASE, ""),
        "Architecture": tags.get(RPMTAG_ARCH, ""),
    }


# ------------------------------------------------------- Android binary XML

AXML_STRING_POOL = 0x0001
AXML_START_ELEMENT = 0x0102
UTF8_FLAG = 0x100
TYPE_STRING = 0x03
TYPE_INT_DEC = 0x10
NO_ENTRY = 0xFFFFFFFF


def _axml_strings(data: bytes, start: int) -> list:
    header_size = struct.unpack("<H", data[start + 2:start + 4])[0]
    count, _styles, flags, strings_start, _styles_start = struct.unpack(
        "<IIIII", data[start + 8:start + 28])
    offsets = struct.unpack(
        f"<{count}I", data[start + header_size:start + header_size + 4 * count])
    pool = start + strings_start
    utf8 = (flags & UTF8_FLAG) != 0
    strings = []
    for relative in offsets:
        pos = pool + relative
        if utf8:
            # Character count, then byte count; each may use two bytes.
            length = data[pos]
            pos += 1
            if length & 0x80:
                length = ((length & 0x7F) << 8) | data[pos]
                pos += 1
            size = data[pos]
            pos += 1
            if size & 0x80:
                size = ((size & 0x7F) << 8) | data[pos]
                pos += 1
            strings.append(data[pos:pos + size].decode("utf-8", "replace"))
        else:
            length = struct.unpack("<H", data[pos:pos + 2])[0]
            pos += 2
            if length & 0x8000:
                length = ((length & 0x7FFF) << 16) | struct.unpack(
                    "<H", data[pos:pos + 2])[0]
                pos += 2
            strings.append(
                data[pos:pos + 2 * length].decode("utf-16-le", "replace"))
        if len(strings) > 10000:  # corrupt pool: stop instead of running on
            break
    return strings


def read_apk(path: str) -> dict:
    try:
        with zipfile.ZipFile(path) as archive:
            data = archive.read("AndroidManifest.xml")
    except (KeyError, zipfile.BadZipFile) as error:
        raise PackageError(f"AndroidManifest.xml: {error}") from error
    if len(data) < 8 or struct.unpack("<H", data[0:2])[0] != 0x0003:
        raise PackageError("not a binary AndroidManifest.xml")
    strings: list = []
    # Resource ids let a renamed attribute still be recognised; the name
    # strings are enough for the two attributes read here.
    offset = struct.unpack("<H", data[2:4])[0]
    while offset + 8 <= len(data):
        ctype, header_size, size = struct.unpack("<HHI", data[offset:offset + 8])
        if size < 8:
            break
        if ctype == AXML_STRING_POOL:
            strings = _axml_strings(data, offset)
        elif ctype == AXML_START_ELEMENT:
            extension = offset + header_size
            _ns, name_index = struct.unpack("<II", data[extension:extension + 8])
            attribute_start, attribute_size, attribute_count = struct.unpack(
                "<HHH", data[extension + 8:extension + 14])
            if name_index < len(strings) and strings[name_index] == "manifest":
                fields: dict = {"Package": ""}
                for index in range(attribute_count):
                    base = extension + attribute_start + index * attribute_size
                    _ans, aname, raw, _tsize, _res0, dtype, value = \
                        struct.unpack("<IIIHBBI", data[base:base + 20])
                    if aname >= len(strings):
                        continue
                    key = strings[aname]
                    if key == "package" and dtype == TYPE_STRING:
                        fields["Package"] = strings[value] if value < len(
                            strings) else ""
                    elif key == "versionName":
                        if raw != NO_ENTRY:
                            fields["Version"] = (
                                strings[raw] if raw < len(strings) else "")
                        elif dtype == TYPE_STRING and value < len(strings):
                            fields["Version"] = strings[value]
                    elif key == "versionCode" and dtype in (TYPE_INT_DEC, 0x11):
                        fields["versionCode"] = value if value < 0x80000000 \
                            else value - 0x100000000
                return fields
        offset += size
    raise PackageError("no <manifest> element in AndroidManifest.xml")


READERS = {
    ".deb": read_deb,
    ".rpm": read_rpm,
    ".apk": read_apk,
}

# What a complete desktop+android release contains, as (prefix, suffix) pairs;
# "*" means "any name". Each entry only has to appear once: the point is to
# catch a silently skipped artifact, not to freeze file names.
REQUIRED_ASSETS = [
    ("*", ".deb"),
    ("*", ".rpm"),
    ("*", ".AppImage"),
    ("*", ".apk"),
    ("*", "-native-setup-x64.exe"),
    ("*", "-native-setup-x86.exe"),
    ("*", "-native-portable-x64.exe"),
    ("*", "-native-portable-x86.zip"),
    ("*", "-setup-x64.exe"),
    ("*", "-portable-x64.exe"),
    ("moLinkHost-", "-x64.exe"),
    ("moLinkHost-", "-x86.exe"),
]

# Assets of a platform whose builder this repository can switch off
# (`SKIP_MACOS`). docs/release-policy.md §3 lists the dmg as part of a release,
# so it is required unless the run says that builder did not run: a macOS job
# that silently produced nothing must not look like a complete release.
PLATFORM_ASSETS = {
    "macos": [("*", ".dmg")],
}


def _asset_present(name: str, prefix: str, suffix: str) -> bool:
    if prefix == "*":
        return name.endswith(suffix)
    return name.startswith(prefix) and name.endswith(suffix)


def sha256(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def check_file(path: str, expected: str) -> tuple[bool, str]:
    name = os.path.basename(path)
    extension = os.path.splitext(name)[1]
    reader = READERS.get(extension)
    if reader is None:
        return True, f"skip {name}: no version field read for {extension or 'this type'}"
    try:
        fields = reader(path)
    except PackageError as error:
        return False, f"FAIL {name}: {error}"
    version = fields.get("Version", "")
    detail = " ".join(
        f"{key}={value}" for key, value in fields.items() if value != "")
    if version != expected:
        return False, f"FAIL {name}: {detail} (expected Version={expected})"
    return True, f"ok   {name}: {detail}"


def main(argv: list) -> int:
    parser = argparse.ArgumentParser(
        description="assert a built package carries the release version")
    parser.add_argument("--expected", required=True,
                        help="version the release is being cut for, without 'v'")
    parser.add_argument("files", nargs="*", help="package files to inspect")
    parser.add_argument("--dir", help="inspect every package in this folder")
    parser.add_argument("--require-set", action="store_true",
                        help="also require one of every release asset kind")
    parser.add_argument("--skip-macos", action="store_true",
                        help="the macOS builder did not run; its dmg is not "
                             "required (SKIP_MACOS)")
    parser.add_argument("--name-version", action="store_true",
                        help="also require the version in every file name")
    parser.add_argument("--quiet", action="store_true",
                        help="only print failures and the sha256 table")
    args = parser.parse_args(argv)

    files = list(args.files)
    if args.dir:
        for entry in sorted(os.listdir(args.dir)):
            candidate = os.path.join(args.dir, entry)
            if os.path.isfile(candidate):
                files.append(candidate)
    if not files:
        print("check-package-versions: no files given", file=sys.stderr)
        return 2

    failures: list = []
    details: list = []
    for path in files:
        ok, line = check_file(path, args.expected)
        if not ok:
            failures.append(line)
        details.append(line)

    if args.name_version:
        for path in files:
            name = os.path.basename(path)
            if args.expected not in name:
                line = f"FAIL {name}: file name does not carry {args.expected}"
                failures.append(line)
                details.append(line)

    if args.require_set:
        names = [os.path.basename(path) for path in files]
        required = list(REQUIRED_ASSETS)
        if args.skip_macos:
            print("note: macOS assets not required in this run (--skip-macos)")
        else:
            required += PLATFORM_ASSETS["macos"]
        for prefix, suffix in required:
            if not any(_asset_present(name, prefix, suffix) for name in names):
                label = suffix if prefix == "*" else f"{prefix}*{suffix}"
                line = f"FAIL release set: missing a {label} asset"
                failures.append(line)
                details.append(line)

    if not args.quiet:
        for line in details:
            print(line)
    else:
        for line in details:
            if line.startswith("FAIL"):
                print(line)

    print("sha256:")
    for path in files:
        print(f"  {sha256(path)}  {os.path.basename(path)}")

    if failures:
        print(f"check-package-versions: {len(failures)} problem(s)",
              file=sys.stderr)
        return 1
    print(f"check-package-versions: ok ({len(files)} file(s), "
          f"version {args.expected})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
