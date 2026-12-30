#!/bin/bash
# Check a built XR872 AWIH image (xr_system.img) against what the firmware
# assumes about it at run time:
#   - the app section header sits at image offset 0x8000 (image.cfg 32K) and
#     the app_xip header at 0x13000 (image.cfg 76K): hokku_app.c maps XIP at
#     <slot image start> + 0x13040, so a moved app_xip would fault on boot;
#   - the app section body ends before 0x13000 (no overlap with app_xip);
#   - the app section (SRAM-loaded, not the bootloader, not XIP) carries the
#     image identity markers exactly once (common/all/image_marker.h):
#       "HOKKU_TARGET:<board id>;" and "HOKKU_TRIAL:<0|1>;", each followed by NUL,
#     and no marker for another screen or the other trial value;
#   - neither the bootloader region nor the app_xip section carries a marker.
# Uses only od/dd/tr/grep (the builder image has no python).
#
# Usage: check_image.sh <xr_system.img> <board id> <trial 0|1>
set -e
set -o pipefail

IMG="$1"
ID="$2"
TRIAL="$3"

die() { echo "check_image: FAIL $*" >&2; exit 1; }

[ -f "$IMG" ] || die "no such image: $IMG"
case "$TRIAL" in 0|1) ;; *) die "trial must be 0 or 1, got '$TRIAL'" ;; esac
echo "$ID" | grep -qxE '[a-z0-9_]{1,32}' || die "bad board id '$ID'"

APP_OFF=$((0x8000))
XIP_OFF=$((0x13000))
MAGIC=$((0x48495741))          # "AWIH"
APP_ID=$((0xA5FE5A01))
XIP_ID=$((0xA5FD5A02))
HDR=64

u32() {   # u32 <offset>: little-endian word of the image at offset
    od -An -tu4 -j "$1" -N4 "$IMG" | tr -d ' \n'
}

size=$(wc -c < "$IMG" | tr -d ' ')
[ "$size" -gt $((XIP_OFF + HDR)) ] || die "image too small ($size bytes)"

[ "$(u32 $APP_OFF)" = "$MAGIC" ]          || die "no section header at 0x8000"
[ "$(u32 $((APP_OFF + 36)))" = "$APP_ID" ] || die "section at 0x8000 is not the app"
[ "$(u32 $XIP_OFF)" = "$MAGIC" ]          || die "no section header at 0x13000"
[ "$(u32 $((XIP_OFF + 36)))" = "$XIP_ID" ] || die "section at 0x13000 is not app_xip"

app_len=$(u32 $((APP_OFF + 24)))
xip_len=$(u32 $((XIP_OFF + 24)))
[ "$app_len" -gt 0 ] || die "empty app section"
[ $((APP_OFF + HDR + app_len)) -le "$XIP_OFF" ] ||
    die "app section (0x$(printf %x "$app_len") bytes) runs into app_xip at 0x13000"

T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
part() {   # part <offset> <length> <out>; offsets are multiples of 64 here
    dd if="$IMG" of="$3.blk" bs=64 skip=$(($1 / 64)) count=$((($2 + 63) / 64)) 2>/dev/null
    head -c "$2" "$3.blk" > "$3"
}
part 0 "$APP_OFF" "$T/boot"
part $((APP_OFF + HDR)) "$app_len" "$T/app"
part $((XIP_OFF + HDR)) "$xip_len" "$T/xip"

# Strings as lines (NUL -> newline); a marker is a line ending in it.
count() {   # count <file> <regex>
    tr '\0' '\n' < "$1" | LC_ALL=C grep -acE "$2" || true
}

TGT='HOKKU_TARGET:[a-z0-9_]{1,32};$'
TRL='HOKKU_TRIAL:[01];$'

own=$(count "$T/app" "HOKKU_TARGET:${ID};\$")
all=$(count "$T/app" "$TGT")
trial=$(count "$T/app" "HOKKU_TRIAL:${TRIAL};\$")
trials=$(count "$T/app" "$TRL")

[ "$own" = 1 ]    || die "app section has $own 'HOKKU_TARGET:${ID};' markers, want 1"
[ "$all" = 1 ]    || die "app section has a target marker for another screen"
[ "$trial" = 1 ]  || die "app section has $trial 'HOKKU_TRIAL:${TRIAL};' markers, want 1"
[ "$trials" = 1 ] || die "app section has a trial marker of the other value"

for part in boot xip; do
    n=$(( $(count "$T/$part" "$TGT") + $(count "$T/$part" "$TRL") ))
    [ "$n" = 0 ] || die "marker found in the $part region"
done

echo "check_image: OK - app 0x8000 (+0x$(printf %x "$app_len")), app_xip 0x13000," \
     "markers HOKKU_TARGET:${ID}; HOKKU_TRIAL:${TRIAL}; in the app section only"
