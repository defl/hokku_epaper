#!/bin/bash
# Build the Bigme F13 (XR872) firmware via Docker and collect it into firmware/release/.
#
# Portable entry point (Git Bash on Windows, Linux, Raspberry Pi). Runs the
# XR872 builder image (the F7's toolchain, built once with
#   docker build -t hokku-bigme_f13-builder firmware/bigme_f7
# ) with the repo and the pinned xr872_sdk checkout (firmware/bigme_f7/sdk_patches
# applied) mounted, then runs ci-build.sh inside it.
#
# Env overrides:
#   XR872_SDK       path to the xr872_sdk checkout (default: sibling of the repo)
#   BUILDER_IMAGE   builder image tag (default: hokku-bigme_f13-builder:latest)
#   HOKKU_TRIAL     1 = the trial image (firmware/release/trial/hokku-bigme_f13-<version>-trial.img)
set -e

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
SDK="${XR872_SDK:-$REPO/../xr872_sdk}"
IMAGE="${BUILDER_IMAGE:-hokku-bigme_f13-builder:latest}"

if [ ! -d "$SDK" ]; then
    echo "ERROR: xr872_sdk not found at '$SDK' — clone it or set XR872_SDK." >&2
    exit 1
fi

# On Windows/Git Bash, Docker Desktop needs Windows-style mount paths.
mount_path() {
    case "$(uname -s)" in
        MINGW* | MSYS* | CYGWIN*) (cd "$1" && pwd -W) ;;
        *) (cd "$1" && pwd) ;;
    esac
}

exec docker run --rm \
    -v "$(mount_path "$REPO"):/hokku_epaper" \
    -v "$(mount_path "$SDK"):/xr872_sdk" \
    -e HOKKU_TRIAL="${HOKKU_TRIAL:-0}" \
    -e HOKKU_TRIAL_MODE="${HOKKU_TRIAL_MODE:-serial}" \
    "$IMAGE" bash -lc \
    'cd /hokku_epaper/firmware/bigme_f13 && XR872_SDK=/xr872_sdk CC_DIR=/usr/bin bash ci-build.sh'
