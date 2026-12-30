#!/bin/bash
# Tests for check_image.sh on synthetic AWIH images (no toolchain needed).
# Run by firmware/bigme_f13/ci-build.sh before the real check; runnable on its
# own: bash <this file>.
set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CHECK="$HERE/check_image.sh"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fails=0

le32() { printf "\\\\x%02x\\\\x%02x\\\\x%02x\\\\x%02x" $(($1 & 255)) $((($1 >> 8) & 255)) $((($1 >> 16) & 255)) $((($1 >> 24) & 255)); }

# header <file> <offset> <id> <body_len>: a 64-byte section header (only the
# fields check_image.sh reads: magic, body_len, id)
header() {
    local h
    h="$(le32 $((0x48495741)))\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00"
    h="$h\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00$(le32 "$4")\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00$(le32 "$3")"
    printf "$h" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}

# image <file> <app body (printf format)> [xip body] [boot bytes]
image() {
    local body len
    head -c $((0x20000)) /dev/zero > "$1"
    body="$2"
    printf "$body" > "$T/body"
    len=$(wc -c < "$T/body" | tr -d ' ')
    header "$1" $((0x8000)) $((0xA5FE5A01)) "$len"
    dd if="$T/body" of="$1" bs=1 seek=$((0x8040)) conv=notrunc 2>/dev/null
    printf "${3:-xipcode}" > "$T/xbody"
    header "$1" $((0x13000)) $((0xA5FD5A02)) "$(wc -c < "$T/xbody" | tr -d ' ')"
    dd if="$T/xbody" of="$1" bs=1 seek=$((0x13040)) conv=notrunc 2>/dev/null
    [ -z "$4" ] || printf "$4" | dd of="$1" bs=1 seek=16 conv=notrunc 2>/dev/null
}

expect() {   # expect <name> <rc> <img> <id> <trial>
    local rc=0
    bash "$CHECK" "$3" "$4" "$5" > "$T/out" 2>&1 || rc=$?
    if [ "$rc" = "$2" ]; then echo "PASS  $1"; else
        echo "FAIL  $1 (rc $rc, want $2)"; sed 's/^/      /' "$T/out"; fails=$((fails + 1)); fi
}

GOOD='code\x00HOKKU_TARGET:bigme_f13;\x00\x01\x02HOKKU_TRIAL:0;\x00more'
image "$T/a" "$GOOD";                 expect "ok: production F13 image" 0 "$T/a" bigme_f13 0
                                      expect "wrong trial value expected" 1 "$T/a" bigme_f13 1
                                      expect "wrong screen expected" 1 "$T/a" bigme_f7 0
image "$T/b" 'code\x00HOKKU_TARGET:bigme_f13;\x00HOKKU_TRIAL:1;\x00'
                                      expect "ok: trial image as trial" 0 "$T/b" bigme_f13 1
image "$T/c" 'HOKKU_TARGET:bigme_f13;\x00HOKKU_TRIAL:0;\x00HOKKU_TARGET:bigme_f7;\x00'
                                      expect "foreign target marker too" 1 "$T/c" bigme_f13 0
image "$T/d" 'HOKKU_TARGET:bigme_f13;\x00HOKKU_TRIAL:0;\x00HOKKU_TRIAL:1;\x00'
                                      expect "both trial values" 1 "$T/d" bigme_f13 0
image "$T/e" 'HOKKU_TARGET:bigme_f13;x\x00HOKKU_TRIAL:0;\x00'
                                      expect "target not NUL-terminated" 1 "$T/e" bigme_f13 0
image "$T/f" "$GOOD" 'x\x00HOKKU_TRIAL:0;\x00'
                                      expect "marker in app_xip" 1 "$T/f" bigme_f13 0
image "$T/g" "$GOOD" "" 'HOKKU_TARGET:bigme_f13;\x00'
                                      expect "marker in the bootloader region" 1 "$T/g" bigme_f13 0
image "$T/h" "$GOOD"; printf 'XXXX' | dd of="$T/h" bs=1 seek=$((0x13000)) conv=notrunc 2>/dev/null
                                      expect "app_xip header moved" 1 "$T/h" bigme_f13 0
image "$T/j" 'HOKKU_TARGET:bigme_f13;\x00HOKKU_TRIAL:0\x00'
                                      expect "trial marker without its semicolon" 1 "$T/j" bigme_f13 0
image "$T/i" "$GOOD"; header "$T/i" $((0x8000)) $((0xA5FE5A01)) $((0xB000))
                                      expect "app section overlaps app_xip" 1 "$T/i" bigme_f13 0

if [ "$fails" -ne 0 ]; then echo "check_image_test: $fails FAILED"; exit 1; fi
echo "check_image_test: all passed"
