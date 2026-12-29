#!/bin/bash
# Build the Hokku server Debian package.
# Run from the python/ directory. The finished .deb (plus .buildinfo /
# .changes) lands in <repo-root>/build/.
set -e

cd "$(dirname "$0")"
PKG_DIR="$(pwd)"
REPO_ROOT="$(cd .. && pwd)"
# Docker builds in a private copy and exports only this build into the bind mount.
BUILDS_DIR="${HOKKU_DEB_OUTPUT:-$REPO_ROOT/build}"

# debian/rules installs the accepted firmware directly from firmware/release.
# Stage the default image inside python/ for debian/install.
LOGO_SRC="$REPO_ROOT/images/logo/logo_alt_white.png"
if [ ! -f "$LOGO_SRC" ]; then
    echo "ERROR: $LOGO_SRC not found (default placeholder image)." >&2
    exit 1
fi
rm -rf "$PKG_DIR/default_image"
mkdir -p "$PKG_DIR/default_image"
cp "$LOGO_SRC" "$PKG_DIR/default_image/"

version=$(dpkg-parsechangelog -SVersion)
echo "Building hokku-server Debian package $version..."
dpkg-buildpackage -us -uc -b

# Don't re-export older packages left in the repository root.
prefix="hokku-server_${version}_"
mkdir -p "$BUILDS_DIR"
mv "$REPO_ROOT/${prefix}all.deb" "$REPO_ROOT/$prefix"*.buildinfo \
   "$REPO_ROOT/$prefix"*.changes "$BUILDS_DIR/"
echo "Done. Package: $BUILDS_DIR/${prefix}all.deb"
