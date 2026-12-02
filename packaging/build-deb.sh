#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a native .deb package for Xeon on Debian Testing / Ubuntu 26.04+.
set -euo pipefail

VERSION="${1:?usage: build-deb.sh <version> <distro-tag> <out-dir> [--bundle-wlroots]}"
DISTRO_TAG="${2:?usage: build-deb.sh <version> <distro-tag> <out-dir> [--bundle-wlroots]}"
OUT_DIR="${3:?usage: build-deb.sh <version> <distro-tag> <out-dir> [--bundle-wlroots]}"
BUNDLE_WLR="${4:-}"

# Strip leading 'v' from tag if present
DEB_VER="${VERSION#v}"
DEB_ARCH="$(dpkg --print-architecture)"
MULTIARCH="$(dpkg-architecture -qDEB_HOST_MULTIARCH)"
BUILD_DIR="build-deb-${DISTRO_TAG}-${DEB_ARCH}"
STAGE_DIR="$(mktemp -d)"
chmod 0755 "$STAGE_DIR"
trap 'rm -rf "$STAGE_DIR" debian' EXIT

MESON_ARGS=(
  --prefix=/usr
  --buildtype=release
  -Dxwayland=enabled
  -Dplugins=enabled
  -Dlabnag=disabled
  -Dman-pages=enabled
  -Dnls=enabled
  -Dsystemd-session=auto
)

if [ "$BUNDLE_WLR" = "--bundle-wlroots" ]; then
  MESON_ARGS+=(
    --force-fallback-for=wlroots
    -Dwlroots:default_library=shared
    -Dwlroots:renderers=gles2,vulkan
    -Dwlroots:xwayland=enabled
    -Dwlroots:examples=false
  )
fi

rm -rf "$BUILD_DIR"
meson setup "$BUILD_DIR" "${MESON_ARGS[@]}"
meson compile -C "$BUILD_DIR"

test -x "${BUILD_DIR}/xeon"
test -f "${BUILD_DIR}/plugins/fx/libxeon-fx.so"

DESTDIR="$STAGE_DIR" meson install -C "$BUILD_DIR" --no-rebuild
install -Dm644 LICENSE "$STAGE_DIR/usr/share/doc/xeon/copyright"
install -Dm644 README.md "$STAGE_DIR/usr/share/doc/xeon/README.md"
install -Dm644 CHANGELOG.md "$STAGE_DIR/usr/share/doc/xeon/CHANGELOG.md"

FX_SO="$(find "$STAGE_DIR/usr/lib" -name 'libxeon-fx.so' | head -n 1)"
test -n "$FX_SO"

SHLIB_TARGETS=("$STAGE_DIR/usr/bin/xeon" "$FX_SO")
SHLIB_ARGS=()

if [ "$BUNDLE_WLR" = "--bundle-wlroots" ]; then
  PRIV_LIBDIR="$STAGE_DIR/usr/lib/${MULTIARCH}/xeon"
  mkdir -p "$PRIV_LIBDIR"
  find "$STAGE_DIR/usr/lib" -maxdepth 2 -name 'libwlroots-0.20.so*' \
    -exec mv -v {} "$PRIV_LIBDIR/" \;
  # Remove wlroots dev headers/pkgconfig so the package never conflicts with system wlroots
  rm -rf "$STAGE_DIR/usr/include" "$STAGE_DIR/usr/lib/${MULTIARCH}/pkgconfig"
  patchelf --set-rpath "\$ORIGIN/../lib/${MULTIARCH}/xeon" "$STAGE_DIR/usr/bin/xeon"
  patchelf --set-rpath "\$ORIGIN/.." "$FX_SO"
  BUNDLED_WLR="$(find "$PRIV_LIBDIR" -name 'libwlroots-0.20.so*' -type f | head -n 1)"
  test -n "$BUNDLED_WLR"
  SHLIB_TARGETS+=("$BUNDLED_WLR")
  SHLIB_ARGS=("-l${PRIV_LIBDIR}" --ignore-missing-info)
fi

mkdir -p "$STAGE_DIR/DEBIAN"

# Compute exact shared-library runtime dependencies via dpkg-shlibdeps
mkdir -p debian
cat > debian/control <<'EOF'
Source: xeon
Section: x11
Priority: optional
Maintainer: Xeon Maintainers <noreply@github.com>

Package: xeon
Architecture: any
EOF

DEPS="$(dpkg-shlibdeps -O "${SHLIB_ARGS[@]}" "${SHLIB_TARGETS[@]}" \
  | sed -n 's/^shlibs:Depends=//p')"

INSTALLED_SIZE="$(du -sk "$STAGE_DIR" | awk '{print $1}')"

mkdir -p "$STAGE_DIR/DEBIAN"
cat > "$STAGE_DIR/DEBIAN/control" <<EOF
Package: xeon
Version: ${DEB_VER}-1
Section: x11
Priority: optional
Architecture: ${DEB_ARCH}
Installed-Size: ${INSTALLED_SIZE}
Depends: ${DEPS}
Recommends: xwayland, xdg-desktop-portal-wlr
Maintainer: Xeon Maintainers <noreply@github.com>
Homepage: https://xunflash.github.io/xeon/
Description: Vulkan-accelerated Wayland stacking compositor
 Xeon is a wlroots 0.20 Wayland stacking compositor forked from labwc 0.20.3,
 featuring a hot-reloadable C plugin ABI and a native Vulkan 1.1 visual effects
 plugin (libxeon-fx.so) providing Dual Kawase frosted blur, Liquid Glass
 refraction, analytical SDF corner rounding, hollow Gaussian drop shadows,
 120 Hz spring animations, and a Deck Carousel Alt+Tab switcher.
EOF

mkdir -p "$OUT_DIR"
OUT_DEB="${OUT_DIR}/xeon_${DEB_VER}_${DISTRO_TAG}_${DEB_ARCH}.deb"
dpkg-deb --root-owner-group --build "$STAGE_DIR" "$OUT_DEB"
echo "Built: $OUT_DEB"
dpkg-deb --info "$OUT_DEB"
