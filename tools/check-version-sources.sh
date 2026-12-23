#!/usr/bin/env bash
# Every place the product version is written must agree with
# backend/src/version.h.
#
# This gate used to run only when a v* tag was pushed, so a pull request that
# bumped fifteen of the sixteen copies merged green and the release job died at
# its first step -- no assets were published for a tag that already existed.
# It now runs on every pull request (1 of 16 copies stale = red, ~10 s), and the
# tag name is checked as well when this runs for a tag.
#
# Usage: tools/check-version-sources.sh [root]
#   root defaults to the repository this script lives in.
set -euo pipefail

root=${1:-$(cd "$(dirname "$0")/.." && pwd)}
cd "$root"

fail() { echo "::error title=version-mismatch::$*" >&2; exit 1; }

core=$(sed -n 's/^#define MOLINK_VERSION "\(.*\)"/\1/p' backend/src/version.h)
[ -n "$core" ] || fail "backend/src/version.h has no MOLINK_VERSION"

frontend=$(python3 -c 'import json; print(json.load(open("frontend/package.json"))["version"])')
[ "$frontend" = "$core" ] || fail "frontend/package.json=$frontend, version.h=$core"

native=$(sed -n 's/.*kNativeVersion\[\] = L"\(.*\)";/\1/p' shell/windows/ui_kit_demo.cpp)
[ "$native" = "$core" ] || fail "kNativeVersion=$native, version.h=$core"

mobile=$(sed -n 's/.*findProperty("molinkVersion") as String?) ?: "\([0-9][0-9.]*\)".*/\1/p' mobile/android/app/build.gradle.kts)
[ "$mobile" = "$core" ] || fail "appVersionName fallback=$mobile, version.h=$core"

android_native=$(sed -n 's/^[[:space:]]*versionName = "\([0-9][0-9.]*\)".*/\1/p' mobile/android-native/app/build.gradle.kts | head -1)
[ "$android_native" = "$core" ] || fail "mobile/android-native versionName=$android_native, version.h=$core"

for f in packaging/linux/build-deb.sh packaging/linux/build-rpm.sh \
         packaging/linux/build-appimage.sh packaging/macos/build-dmg.sh; do
  got=$(sed -n 's/.*VERSION:-\([0-9][0-9.]*\).*/\1/p' "$f" | head -1)
  [ "$got" = "$core" ] || fail "$f default VERSION=$got, version.h=$core"
done

for f in packaging/windows/installer.iss packaging/windows/win7-x86-installer.iss \
         packaging/windows/host-only.iss; do
  got=$(sed -n 's/^  #define AppVersion "\(.*\)"/\1/p' "$f" | head -1)
  [ "$got" = "$core" ] || fail "$f AppVersion=$got, version.h=$core"
done

got=$(sed -n 's/^  !define VERSION "\(.*\)"/\1/p' packaging/windows/portable.nsi | head -1)
[ "$got" = "$core" ] || fail "portable.nsi VERSION=$got, version.h=$core"

got=$(sed -n 's/.*\[string\]\$Version = "\(.*\)".*/\1/p' packaging/windows/build-win7-x86.ps1 | head -1)
[ "$got" = "$core" ] || fail "build-win7-x86.ps1 default Version=$got, version.h=$core"

got=$(sed -n 's/.*\[string\]\$Version = "\(.*\)".*/\1/p' packaging/windows/build-host-only.ps1 | head -1)
[ "$got" = "$core" ] || fail "build-host-only.ps1 default Version=$got, version.h=$core"

got=$(grep -oE "ref_name \|\| '[0-9]+\.[0-9]+\.[0-9]+'" .github/workflows/release-desktop.yml \
      | grep -oE "[0-9]+\.[0-9]+\.[0-9]+" | head -1)
[ "$got" = "$core" ] || fail "release-desktop PKG_VERSION fallback=$got, version.h=$core"

if [ "${GITHUB_REF_TYPE:-}" = tag ]; then
  tag="${GITHUB_REF_NAME#v}"
  [ "$tag" = "$core" ] || fail "tag $GITHUB_REF_NAME does not match version $core"
fi

echo "version sources agree: $core"
