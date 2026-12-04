#!/usr/bin/env python3
"""Enforce docs/release-policy.md on the version number.

Allowed moves, given the base branch version:
  * patch +1            development / bug-fix build
  * minor +1, patch 0   formal release
  * major +1            only with the project-management label (checked by the
                        workflow, not here)
Anything else - unchanged, decreasing, skipping a number - fails.
"""
import sys


def parts(text):
    major, minor, patch = text.split('.')
    return int(major), int(minor), int(patch)


def main():
    base = parts(sys.argv[1])
    head = parts(sys.argv[2])
    if head == base:
        print('::error title=version-unchanged::版本号没动：改了代码就要把第三位加一')
        return 1
    if head < base:
        print('::error title=version-decreased::版本号不能回退')
        return 1
    if head[0] != base[0]:
        if head[0] == base[0] + 1:
            return 0  # the label is checked by the next step
        print('::error title=major-jump::主版本只能加一，且需项目管理批准')
        return 1
    patch_ok = head[1] == base[1] and head[2] == base[2] + 1
    minor_ok = head[1] == base[1] + 1 and head[2] == 0
    if not (patch_ok or minor_ok):
        print(
            '::error title=version-increment::只允许第三位 +1（开发/补丁）'
            '或第二位 +1 且第三位归零（正式发布），收到 '
            + '.'.join(map(str, base))
            + ' -> '
            + '.'.join(map(str, head))
        )
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
