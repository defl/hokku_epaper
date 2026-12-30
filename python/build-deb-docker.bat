@echo off
setlocal

:: Resolve repo root (one level above this script's directory)
for %%I in ("%~dp0..") do set "REPO_ROOT=%%~fI"

echo Building hokku-server Debian package via Docker...

docker run --rm ^
    --volume "%REPO_ROOT%:/workspace" ^
    --workdir /workspace/python ^
    debian:bookworm ^
    bash -c "set -e && apt-get update -qq && apt-get install -y --no-install-recommends build-essential debhelper dh-python python3 python3-setuptools pybuild-plugin-pyproject && cp -a /workspace /build && cd /build/python && chmod a-x debian/install debian/control debian/changelog debian/hokku-server.service && HOKKU_DEB_OUTPUT=/workspace/build bash build-deb.sh"

if errorlevel 1 (
    echo Error: Docker build failed.
    exit /b 1
)
