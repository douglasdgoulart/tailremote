#!/usr/bin/env bash
# Build a .deb of the X11 host from a finished CMake build (Debian-family:
# Linux Mint, LMDE, Ubuntu, Debian). Library dependencies are computed by
# dpkg-shlibdeps for the distro it runs on, so build it inside that distro
# (testenv/ does this per container).
# Usage: build-deb.sh <cmake-build-dir> <out-dir> [version] [revision]
set -euo pipefail
BUILD=$(realpath "$1"); OUT=$(realpath -m "$2"); PKG_VERSION=${3:-2.2.0}  # not VERSION: /etc/os-release below defines it
PKG_REVISION=${4:-${TAILREMOTE_DEB_REVISION:-2}}
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
. /etc/os-release
DISTTAG=$(echo "${ID}${VERSION_ID:-}" | tr -cd 'a-z0-9.')
ARCH=$(dpkg --print-architecture)
STAGE=$(mktemp -d)
PKG="$STAGE/pkg"

install -Dm755 "$BUILD/tailremote" "$PKG/usr/bin/tailremote"
strip --strip-all "$PKG/usr/bin/tailremote"
install -Dm644 "$ROOT/linux/packaging/x11/tailremote-host.service" "$PKG/usr/lib/systemd/user/tailremote-host.service"
install -Dm644 "$ROOT/linux/packaging/x11/tailremote.desktop" "$PKG/usr/share/applications/tailremote.desktop"
mkdir -p "$PKG/usr/share/tailremote/web"
cp -a "$ROOT/web/." "$PKG/usr/share/tailremote/web/"
install -Dm644 "$ROOT/web/icon.svg" "$PKG/usr/share/icons/hicolor/scalable/apps/tailremote.svg"
install -Dm644 "$ROOT/web/icon-180.png" "$PKG/usr/share/icons/hicolor/180x180/apps/tailremote.png"
install -Dm644 "$ROOT/LICENSE" "$PKG/usr/share/doc/tailremote/copyright"

# Shared-library dependencies of the binary, as this distro names them.
mkdir -p "$STAGE/debian"
printf 'Source: tailremote\n\nPackage: tailremote\nArchitecture: any\n' >"$STAGE/debian/control"
DEPS=$(cd "$STAGE" && dpkg-shlibdeps -O "$PKG/usr/bin/tailremote" 2>/dev/null | sed -n 's/^shlibs:Depends=//p')
[ -n "$DEPS" ] || { echo "dpkg-shlibdeps found no dependencies" >&2; exit 1; }

# dlopen()ed at runtime: Hub UI (cairo/pango), peer probing (curl), VA-API encode.
pick() { for p in "$@"; do apt-cache show "$p" >/dev/null 2>&1 && { echo "$p"; return; }; done; }
CURL=$(pick libcurl4t64 libcurl4)
VADRM=$(pick libva-drm2)
RECOMMENDS="libcairo2, libpango-1.0-0, libpangocairo-1.0-0, ${CURL:+$CURL, }${VADRM:+$VADRM, }intel-media-va-driver | mesa-va-drivers, xsel | xclip, libnotify-bin"

mkdir -p "$PKG/DEBIAN"
SIZE=$(du -sk "$PKG/usr" | cut -f1)
cat >"$PKG/DEBIAN/control" <<CTRL
Package: tailremote
Version: ${PKG_VERSION}~x11-${PKG_REVISION}~${DISTTAG}
Architecture: ${ARCH}
Maintainer: TailRemote X11 port <noreply@localhost>
Installed-Size: ${SIZE}
Depends: ${DEPS}
Recommends: ${RECOMMENDS}
Suggests: tailscale
Section: net
Priority: optional
Homepage: https://github.com/LewisOrton/tailremote
Description: zero-relay P2P remote desktop host (X11 port)
 TailRemote host for X11 sessions (Linux Mint Cinnamon, MATE, Xfce and other
 Xorg desktops): XShm capture, XTest input, native X11 clipboard and a
 hardware H.264 encoder (VA-API / NVENC). Viewers connect from any browser
 over Tailscale or the local network.
CTRL
cat >"$PKG/DEBIAN/postinst" <<'POST'
#!/bin/sh
set -e
if [ "$1" = configure ]; then
  command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -q /usr/share/icons/hicolor || true
  echo "TailRemote: start it now with 'tailremote' (Hub window) or enable the background host:"
  echo "  systemctl --user enable --now tailremote-host.service"
fi
POST
chmod 755 "$PKG/DEBIAN/postinst"
mkdir -p "$OUT"
DEB="$OUT/tailremote_${PKG_VERSION}~x11-${PKG_REVISION}~${DISTTAG}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$PKG" "$DEB" >/dev/null
rm -rf "$STAGE"
echo "$DEB"
