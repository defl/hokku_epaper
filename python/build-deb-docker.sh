#!/bin/bash
# Build the hokku-server Debian package inside a Debian Bookworm Docker container.
# Run from anywhere in the repo; artifacts land in <repo-root>/build/.
set -e

cd "$(dirname "$0")"
REPO_ROOT="$(cd .. && pwd)"

echo "Building hokku-server Debian package via Docker..."
mkdir -p "$REPO_ROOT/build"

docker run --rm \
    --volume "$REPO_ROOT:/workspace" \
    --workdir /workspace/python \
    debian:bookworm \
    bash -c "
        set -e
        apt-get update -qq
        apt-get install -y --no-install-recommends \
            build-essential debhelper dh-python python3 python3-setuptools pybuild-plugin-pyproject
        cp -a /workspace /build
        cd /build/python
        chmod a-x debian/install debian/control debian/changelog debian/hokku-server.service
        HOKKU_DEB_OUTPUT=/workspace/build bash build-deb.sh
    "
