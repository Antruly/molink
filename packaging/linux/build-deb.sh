#!/usr/bin/env bash
# Build a Linux .deb from the local source tree.
# Layout: /opt/molink/{bin,lib,web}; the shell finds core and web relative to
# the executable, and the core finds bundled libraries through ../lib.
#
# Virtual clipboard paste (FUSE) is built when libfuse3-dev is installed; the
# runtime packages declare libfuse3-3 and fuse3 (fusermount3). Without the dev
# package the core still builds and falls back to downloading.
set -euo pipefail
trap 'rm -rf "${WORK:-}"' EXIT

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
<<<<<<< HEAD
VERSION=${VERSION:-0.12.56}
=======
VERSION=${VERSION:-0.12.53}
>>>>>>> 97f4e94 (feat(cursor): 默认不把被控端光标画进画面，客户端用本机光标)
ARCH=${ARCH:-$(dpkg --print-architecture)}
# Stage in a real POSIX filesystem: the source tree may live on a mount that
# ignores chmod, and dpkg-deb requires DEBIAN to be exactly 0755.
WORK=${WORK_DIR:-$(mktemp -d /tmp/molink-package.XXXXXX)}
OUT=${OUT_DIR:-$ROOT/build/package}
STAGE="$WORK/stage"
PREFIX=/opt/molink

echo "== configure and build core"
AV1_ARG=()
if [ -n "${MOLINK_AV1_SDK:-}" ]; then
  AV1_ARG+=("-DMOLINK_AV1_SDK=$MOLINK_AV1_SDK")
fi
# Capture the configure output: the FUSE virtual clipboard is optional at build
# time, and a release must not silently ship without it.
cmake -S "$ROOT/backend" -B "$ROOT/backend/build" -DCMAKE_BUILD_TYPE=Release \
  -DMOLINK_ENABLE_AV1=ON -DMOLINK_ENABLE_JPEG=ON -DMOLINK_ENABLE_VPX=ON \
  ${AV1_ARG[@]+"${AV1_ARG[@]}"} ${MOLINK_EXTRA_CMAKE_ARGS:-} \
  | tee "$WORK/configure.log"
if ! grep -q "FUSE virtual clipboard enabled" "$WORK/configure.log"; then
  if [ "${MOLINK_REQUIRE_FUSE:-0}" = "1" ]; then
    echo "error: libfuse3-dev is missing, refusing to build a package without" \
         "virtual clipboard files (set MOLINK_REQUIRE_FUSE=0 to override)" >&2
    exit 1
  fi
  echo "warning: libfuse3-dev not found; the package will download clipboard files"
fi
# The test matrix is large enough that an unbounded -j exhausts the CI
# runner; cap it and let a caller raise the cap.
cmake --build "$ROOT/backend/build" --parallel "${MOLINK_BUILD_JOBS:-4}"

echo "== build frontend"
(cd "$ROOT/frontend" && pnpm install --frozen-lockfile >/dev/null && pnpm build >/dev/null)

echo "== build shell"
cmake -S "$ROOT/shell/native" -B "$ROOT/shell/native/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$ROOT/shell/native/build" --parallel "${MOLINK_BUILD_JOBS:-4}"

echo "== stage"
rm -rf "$STAGE"
mkdir -p "$STAGE$PREFIX/bin" "$STAGE$PREFIX/lib" "$STAGE$PREFIX/web" \
         "$STAGE/usr/bin" "$STAGE/usr/share/applications" \
         "$STAGE/usr/share/icons/hicolor/256x256/apps"
cp "$ROOT/shell/native/build/moLink" "$STAGE$PREFIX/bin/"
cp "$ROOT/backend/build/molink-core" "$STAGE$PREFIX/bin/"
cp -r "$ROOT/frontend/dist/." "$STAGE$PREFIX/web/"

# Bundle non-system libraries from the libuvcpp installation. Prefer the one
# the core was actually linked against: pkg-config may resolve to a stale
# prefix in PKG_CONFIG_PATH, and a mismatched libuvcpp.so makes the packaged
# core die at startup with "undefined symbol" before it prints its ready line.
UVCPP_LIB_DIR=${UVCPP_LIB_DIR:-}
if [ -z "$UVCPP_LIB_DIR" ]; then
  UVCPP_LINKED=$(ldd "$ROOT/backend/build/molink-core" 2>/dev/null \
                 | awk '/libuvcpp\.so/ {print $3; exit}')
  if [ -n "$UVCPP_LINKED" ]; then UVCPP_LIB_DIR=$(dirname "$UVCPP_LINKED"); fi
fi
if [ -z "$UVCPP_LIB_DIR" ] && [ -n "${UVCPP_ROOT:-}" ]; then UVCPP_LIB_DIR="$UVCPP_ROOT/lib"; fi
if [ -z "$UVCPP_LIB_DIR" ]; then
  UVCPP_LIB_DIR=$(pkg-config --variable=libdir uvcpp 2>/dev/null || true)
fi
if [ -n "$UVCPP_LIB_DIR" ] && [ -d "$UVCPP_LIB_DIR" ]; then
  for pattern in 'libuvcpp.so*' 'libllhttp.so*'; do
    cp -P "$UVCPP_LIB_DIR"/$pattern "$STAGE$PREFIX/lib/" 2>/dev/null || true
  done
fi
# AV1 needs SVT-AV1 (host encode) and dav1d (client decode). Bundle both when
# the build found them; the core resolves ../lib through its RPATH.
MULTIARCH=$(gcc -print-multiarch 2>/dev/null || echo x86_64-linux-gnu)
for dir in ${MOLINK_AV1_SDK:+$MOLINK_AV1_SDK/usr/lib/$MULTIARCH} \
           "/usr/lib/$MULTIARCH" /usr/lib64 /usr/lib; do
  [ -d "$dir" ] || continue
  for pattern in 'libSvtAv1Enc.so.*' 'libdav1d.so.*' 'libvpx.so.*'; do
    cp -P "$dir"/$pattern "$STAGE$PREFIX/lib/" 2>/dev/null || true
  done
done
# WebRTC links libdatachannel; bundle it when the core was built with it.
DATACHANNEL_LIB=$(ldd "$ROOT/backend/build/molink-core" 2>/dev/null \
                  | awk '/libdatachannel/{print $3}' | head -n 1)
if [ -n "$DATACHANNEL_LIB" ]; then
  cp -P "$(dirname "$DATACHANNEL_LIB")"/libdatachannel.so* $STAGE$PREFIX/lib/
fi
# VP9/VP8 stream encoding links libvpx; bundle whatever the core resolved.
VPX_LIB=$(ldd "$ROOT/backend/build/molink-core" 2>/dev/null \
          | awk '/libvpx/{print $3}' | head -n 1)
if [ -n "$VPX_LIB" ]; then
  cp -P "$(dirname "$VPX_LIB")"/libvpx.so* $STAGE$PREFIX/lib/
fi

ln -sf "$PREFIX/bin/moLink" "$STAGE/usr/bin/moLink"

cp "$ROOT/shell/assets/icons/icon.png" "$STAGE/usr/share/icons/hicolor/256x256/apps/molink.png"
mkdir -p "$STAGE$PREFIX/share/molink"
cp "$ROOT/shell/assets/icons/icon.png" "$STAGE$PREFIX/share/molink/molink.png"
cat > "$STAGE/usr/share/applications/molink.desktop" <<EOF
[Desktop Entry]
Name=moLink
Comment=Web-first remote desktop
Exec=$PREFIX/bin/moLink
Icon=molink
Terminal=false
Type=Application
Categories=Network;RemoteAccess;
EOF

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<EOF
Package: molink
Version: $VERSION
Architecture: $ARCH
Maintainer: moLink Contributors <molink@example.invalid>
Depends: libgtk-3-0t64 | libgtk-3-0, libwebkit2gtk-4.1-0, libx11-6, libxext6, libxtst6, libxfixes3, libxdamage1, libxrender1, libxi6, libxkbcommon0, zlib1g, libuv1t64 | libuv1, libsqlite3-0, libssl3t64 | libssl3, libjpeg-turbo8 | libjpeg8, libfuse3-3, fuse3, libpipewire-0.3-0t64 | libpipewire-0.3-0, libdbus-1-3
Section: net
Priority: optional
Description: Web-first remote desktop
 moLink captures the screen, streams tiled frames over a local WebSocket and
 injects pointer and keyboard input. The desktop shell is a WebKitGTK window
 around the UI served by molink-core.
EOF

echo "== package"
# dpkg-deb insists on 0755 for DEBIAN; the working tree may be group-writable.
find "$STAGE" -type d -exec chmod 0755 {} +
find "$STAGE" -type f -exec chmod 0644 {} +
chmod 0755 "$STAGE$PREFIX/bin/moLink" "$STAGE$PREFIX/bin/molink-core"
mkdir -p "$OUT"
dpkg-deb --build --root-owner-group "$STAGE" "$OUT/molink_${VERSION}_${ARCH}.deb"
rm -rf "$WORK"
echo "built $OUT/molink_${VERSION}_${ARCH}.deb"
