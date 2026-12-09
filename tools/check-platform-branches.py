#!/usr/bin/env python3
"""Fail when shared core code branches on the platform instead of platform/.

docs/refactor-plan.md §2.1 makes backend/src/platform/ the only layer allowed
to know the operating system. Sockets were one leak (tools/
check-platform-includes.py); preprocessor branches were the other: a shared
file could grow `#if defined(_WIN32) ... #else ... #endif` around real logic
and then behave differently per platform with nobody noticing.

What counts as allowed:

* Anything under backend/src/platform/ (that is the layer).
* A translation unit whose name declares its platform — capture/
  windows_capture.cpp, clipboard/macos_clipboard.mm, audio/pulse_audio.cpp,
  clipboard_image_win.cpp — because the build only compiles the file on the
  platform it belongs to. Its guard may wrap the whole file.
* A branch anywhere else whose body holds only `#include` lines or
  `static_assert`s: an include set or a compile-time constant cross-check can
  never change runtime behaviour, so it does not count as a platform branch.

Everything else is a violation: shared code that would run differently on
another platform, which belongs behind a platform/ interface.

Usage: tools/check-platform-branches.py [--root DIR]
"""

import argparse
import re
import sys
from pathlib import Path

SOURCE_SUFFIXES = {'.cpp', '.cc', '.cxx', '.h', '.hpp', '.hh', '.mm', '.m'}

# A conditional that names the platform. Spelled out because `#if MOLINK_HAVE_X11`
# and feature macros are fine everywhere: they describe what the build found, not
# which OS is running.
BRANCH = re.compile(
    r'^\s*#\s*(?:if|elif|ifdef|ifndef)\b.*'
    r'(?:\b_WIN32\b|\b_WIN64\b|\b__APPLE__\b|\b__linux__\b|\b__unix__\b|'
    r'\b_MSC_VER\b|\b__MINGW32__\b|\bWIN32\b)')

DIRECTIVE = re.compile(r'^\s*#\s*([a-z]+)\b')

# Basenames that declare a platform: the build list compiles one of them.
PLATFORM_NAME = re.compile(
    r'(?:^|_)(?:windows|win32|win64|macos|darwin|x11|linux|posix|pulse|alsa|'
    r'coreaudio|wasapi|win)(?:_|\.|$)', re.IGNORECASE)

STRING_LITERAL = re.compile(r'"(?:[^"\\]|\\.)*"')

# A statement may span lines (`static_assert(a == b,` / `"changed");`), so a new
# statement starts only when the previous one closed every parenthesis.
STATEMENT_START = 'static_assert'


def _body_is_declarative(lines, start):
    """True when the conditional at `start` wraps only includes/static_asserts.

    Walks to the matching #endif, tracking nesting. A line that could run —
    anything that is not preprocessor, comment or a static_assert statement —
    ends the scan with False. compile-time checks and include sets cannot make
    the same shared file behave differently per platform.
    """
    depth = 0
    statement_open = False
    for raw in lines[start:]:
        line = raw.strip()
        if not line or line.startswith('//') or line.startswith('/*') or \
                line.startswith('*'):
            continue
        match = DIRECTIVE.match(raw)
        if match:
            name = match.group(1)
            if name in ('if', 'ifdef', 'ifndef'):
                depth += 1
            elif name == 'endif':
                depth -= 1
                if depth == 0:
                    return True
            continue
        if not statement_open and not line.startswith(STATEMENT_START):
            return False
        code = STRING_LITERAL.sub('""', line)
        balance = code.count('(') - code.count(')')
        statement_open = balance > 0
    return True


def violations(root):
    src = Path(root) / 'backend' / 'src'
    if not src.is_dir():
        raise SystemExit(f'{src} is not a directory')
    found = []
    for path in sorted(src.rglob('*')):
        if path.suffix.lower() not in SOURCE_SUFFIXES or not path.is_file():
            continue
        rel = path.relative_to(src).as_posix()
        if rel.startswith('platform/'):
            continue
        if PLATFORM_NAME.search(path.name):
            continue
        lines = path.read_text(encoding='utf-8', errors='replace').splitlines()
        for index, line in enumerate(lines):
            if not BRANCH.match(line):
                continue
            if _body_is_declarative(lines, index):
                continue
            found.append((rel, index + 1, line.strip()))
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', default=str(Path(__file__).resolve().parent.parent))
    args = parser.parse_args()

    found = violations(args.root)
    if found:
        for rel, number, line in found:
            print(f'::error file=backend/src/{rel},line={number}::'
                  f'平台分支只能出现在 backend/src/platform/ 或按平台命名的文件里'
                  f'（当前：{line}）')
        print(f'{len(found)} violation(s): backend/src 的共享代码里还有只按平台'
              '分叉的判断')
        return 1
    print('platform branches ok: shared code does not branch on the platform')
    return 0


if __name__ == '__main__':
    sys.exit(main())
