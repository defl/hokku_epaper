#!/bin/bash
# Build the Bigme F13 (XR872) firmware image and collect it into firmware/release/.
#
# Runs INSIDE the XR872 builder container (firmware/bigme_f7/Dockerfile: GCC ARM
# + 32-bit libs), with the pinned xr872_sdk (firmware/bigme_f7/sdk_patches
# applied) mounted at /xr872_sdk and CWD = firmware/bigme_f13.
#
# Env:
#   HOKKU_TRIAL_MODE=serial (default), watchdog, panel, network or guarded
#   HOKKU_TRIAL=1   build the selected trial image instead (hokku_app.c
#                   "Trial image": from slot 1 only; verifies the boot cfg
#                   reads slot 0 or enters the ROM download mode),
#                   written to firmware/release/trial/hokku-bigme_f13-<version>-trial.img
#                   (a subdirectory, so release packaging never picks it up)
set -e

: "${XR872_SDK:=/xr872_sdk}"
: "${CC_DIR:=/usr/bin}"
: "${HOKKU_TRIAL:=0}"
export HOKKU_TRIAL_MODE="${HOKKU_TRIAL_MODE:-serial}"
chmod +x "$XR872_SDK/tools/mkimage" 2>/dev/null || true
TOOLS=../common/xr872/tools

case "$HOKKU_TRIAL:$HOKKU_TRIAL_MODE" in
    0:serial) OUTDIR=release;       SUFFIX="" ;;
    1:serial) OUTDIR=release/trial; SUFFIX="-trial" ;;
    1:watchdog|1:panel|1:network) OUTDIR=release/trial; SUFFIX="-trial-$HOKKU_TRIAL_MODE" ;;
    1:guarded) OUTDIR=release/trial; SUFFIX="-guarded" ;;
    *) echo "ERROR: invalid trial mode $HOKKU_TRIAL:$HOKKU_TRIAL_MODE"; exit 1 ;;
esac

# Version is the build input (hokku_version.h); the release filename carries it.
VERSION=$(grep -oP '#define\s+FIRMWARE_VERSION\s+"\K[^"]+' hokku_version.h)
if [ -z "$VERSION" ]; then
    echo "ERROR: could not read FIRMWARE_VERSION from firmware/bigme_f13/hokku_version.h"
    exit 1
fi
BOARD_ID=$(grep -oP '#define\s+HOKKU_BOARD_ID\s+"\K[^"]+' board.h)
if [ "$BOARD_ID" != "bigme_f13" ]; then
    echo "ERROR: firmware/bigme_f13/board.h HOKKU_BOARD_ID is '$BOARD_ID', want bigme_f13"
    exit 1
fi
echo "Version: $VERSION  trial: $HOKKU_TRIAL"

# The checkers' own tests first, so a checker that stopped catching anything
# cannot pass the real image silently.
bash "$TOOLS/check_boot_placement_test.sh"
bash "$TOOLS/check_image_test.sh"

# Always clean: objects live next to their sources (shared with the F7 build
# in firmware/common) and record neither the screen nor the trial setting.
( cd gcc && make clean XR872_SDK="$XR872_SDK" CC_DIR="$CC_DIR" HOKKU_TRIAL="$HOKKU_TRIAL" )
( cd gcc && make image XR872_SDK="$XR872_SDK" CC_DIR="$CC_DIR" HOKKU_TRIAL="$HOKKU_TRIAL" )

# The boot path before XIP is mapped (main task -> main -> platform_init up to
# level0, then level0: rescue hatch, trial guard, boot cfg arm/verify) must not
# reach anything the linker put in XIP: it would fault only on hardware, on
# exactly the path meant to survive a broken image.
OBJDUMP="$CC_DIR/arm-none-eabi-objdump" bash "$TOOLS/check_boot_placement.sh" gcc/hokku_bigme_f13.axf

# Section placement the XIP mapping relies on, and the image identity markers
# in the app (SRAM) section only.
bash "$TOOLS/check_image.sh" image/xr872/xr_system.img "$BOARD_ID" "$HOKKU_TRIAL"

mkdir -p "../$OUTDIR"
cp image/xr872/xr_system.img "../$OUTDIR/hokku-bigme_f13-${VERSION}${SUFFIX}.img"
echo "Image: firmware/$OUTDIR/hokku-bigme_f13-${VERSION}${SUFFIX}.img"
