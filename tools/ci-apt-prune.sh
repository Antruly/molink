#!/usr/bin/env bash
# apt-get update must not die before a single package is installed.
#
# GitHub's ubuntu-latest image ships third-party apt sources next to the
# Ubuntu archive, and the vendor side is not always served for the release the
# image has just moved to: on the resolute image packages.microsoft.com
# answered 403 and apt-get update exited 100, so the linux, drag and
# win7-codecs jobs all failed at their first install step while the code under
# test was fine. Nothing we install comes from those sources, so drop them
# before calling apt.
#
# Usage: sudo tools/ci-apt-prune.sh [sources-dir]
#   sources-dir defaults to /etc/apt/sources.list.d. A fixture directory is
#   accepted so the rule can be exercised without root.
set -euo pipefail

dir=${1:-/etc/apt/sources.list.d}
[ -d "$dir" ] || { echo "apt-prune: $dir does not exist, nothing to do"; exit 0; }

# Only real source lines count: a comment that mentions the host must not take
# a working source file with it.
pattern='^(deb|deb-src|URIs:|Types:)[^#]*packages\.microsoft\.com'

dropped=0
shopt -s nullglob
for f in "$dir"/*.list "$dir"/*.sources; do
  if grep -qiE "$pattern" "$f"; then
    rm -f "$f"
    echo "apt-prune: dropped $(basename "$f") (packages.microsoft.com is not served for this release)"
    dropped=$((dropped + 1))
  fi
done

echo "apt-prune: dropped $dropped source file(s) under $dir"
