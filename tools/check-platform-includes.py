#!/usr/bin/env python3
"""Fail when a core source file outside platform/ names a socket header.

docs/refactor-plan.md makes platform/ the only place that may name an OS API.
Sockets were the loose end: net/ and transport/ each spelled out
`#if defined(_WIN32) #include <winsock2.h> ... #else <netdb.h> ... #endif`,
so a file that only wanted getaddrinfo had to know which platform it was
compiled on, and a fix to the include set (Winsock header order, a missing
netinet/in.h) had to be repeated per file.

backend/src/platform/socket.h is the single owner now; everything else
includes it. This gate keeps a new file from quietly re-adding the branches.

Usage: tools/check-platform-includes.py [--root DIR]
"""

import argparse
import re
import sys
from pathlib import Path

# Headers only platform/socket.h may name. Kept as bare names: the check
# matches `<name>` and "name" inside an #include line, so both spellings of
# the directive are caught.
GUARDED = {
    'winsock2.h',
    'ws2tcpip.h',
    'ws2def.h',
    'arpa/inet.h',
    'netdb.h',
    'sys/socket.h',
    'netinet/in.h',
    'netinet/tcp.h',
    'net/if.h',
    'ifaddrs.h',
}

SOURCE_SUFFIXES = {'.cpp', '.cc', '.cxx', '.h', '.hpp', '.hh'}

INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')


def violations(root):
    src = Path(root) / 'backend' / 'src'
    if not src.is_dir():
        raise SystemExit(f'{src} is not a directory')
    found = []
    for path in sorted(src.rglob('*')):
        if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
            continue
        rel = path.relative_to(src).as_posix()
        if rel.startswith('platform/'):
            continue
        for number, line in enumerate(path.read_text(encoding='utf-8',
                                                     errors='replace')
                                     .splitlines(), 1):
            match = INCLUDE.match(line)
            if match and match.group(1) in GUARDED:
                found.append((rel, number, match.group(1)))
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', default=str(Path(__file__).resolve().parent.parent))
    args = parser.parse_args()

    found = violations(args.root)
    if found:
        for rel, number, header in found:
            print(f'::error file=backend/src/{rel},line={number}::'
                  f'平台 socket 头 <{header}> 只能出现在 backend/src/platform/'
                  f'（改用 platform/socket.h）')
        print(f'{len(found)} violation(s): backend/src 里除 platform/ 之外还有文件'
              '直接包含平台 socket 头')
        return 1
    print('platform includes ok: only backend/src/platform/ names the socket headers')
    return 0


if __name__ == '__main__':
    sys.exit(main())
