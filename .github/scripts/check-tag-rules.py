#!/usr/bin/env python3
"""Fail when a workflow declares a non-v tag trigger.

docs/release-policy.md allows exactly one shape: v<major>.<minor>.<patch>.
Anything else (android-1.2.3, release-*) would publish a second release for a
single platform, which the project forbids.
"""
import glob
import re
import sys

bad = []
for path in glob.glob('.github/workflows/*.yml'):
    text = open(path, encoding='utf-8').read()
    inside = False
    for line in text.splitlines():
        if re.match(r'^\s*tags:\s*$', line):
            inside = True
            continue
        if not inside:
            continue
        match = re.match(r'^\s+-\s+(\S+)', line)
        if match:
            value = match.group(1).strip('\'"')
            if not (value.startswith('v') or value == '**'):
                bad.append(f'{path}: {value}')
            continue
        if not line.strip():
            continue
        inside = False

if bad:
    print('::error title=platform-tag::工作流里出现了非 v* 的 tag 规则：'
          + '; '.join(bad))
    sys.exit(1)
print('tag rules ok')
