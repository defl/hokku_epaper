#!/bin/bash
# Negative and positive tests for check_boot_placement.sh, on synthetic
# `objdump -d --no-show-raw-insn` text (no toolchain needed). Run by
# firmware/bigme_f13/ci-build.sh before the real check; runnable on its own:
# bash <this file>. From tenRabbits' Bigme F7 Pro port (Dmitry Novikov).
set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CHECK="$HERE/check_boot_placement.sh"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fails=0

# expect <name> <expected rc> <disasm text> [roots...]   (default root: "root")
expect() {
    local name="$1" want="$2" text="$3" rc=0
    shift 3
    printf '%b' "$text" > "$T/dis"
    # shellcheck disable=SC2068  # roots are plain words
    CBP_DISASM="$T/dis" CBP_INDIRECT_OK="printer:sink" CBP_UNTIL="$UNTIL" \
        CBP_OPTIONAL_ROOTS="$OPTIONAL" bash "$CHECK" none ${@:-root} > "$T/out" 2>&1 || rc=$?
    if [ "$rc" = "$want" ]; then
        echo "PASS  $name"
    else
        echo "FAIL  $name (rc $rc, want $want)"; sed 's/^/      /' "$T/out"; fails=$((fails + 1))
    fi
}

# CBP_UNTIL / CBP_OPTIONAL_ROOTS for the next expect (none unless set).
UNTIL=""
OPTIONAL=""

# Layout used below: XIP code first (as objdump prints it), then SRAM.
XIPF='00400000 <xipfunc>:\n  400000:\tpush\t{r4, lr}\n  400010:\tpop\t{r4, pc}\n\n'
LEAF='00200100 <leaf>:\n  200100:\tbx\tlr\n\n'

expect "ok: ROM call with +off label, local branch, SRAM callee by address" 0 \
"$XIPF"'00200000 <root>:\n  200000:\tbl\td509 <HAL_Foo+0x4>\n  200004:\tbne.n\t200000 <root>\n  200006:\tbl\t200102 <leaf+0x2>\n  20000a:\tbx\tlr\n\n'"$LEAF"

expect "(a) direct bl into XIP with a +off label" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbl\t400010 <xipfunc+0x10>\n  200004:\tbx\tlr\n\n'"$LEAF"

expect "(a2) XIP call reached only through an SRAM callee labelled +off" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbl\t200104 <leaf+0x4>\n  200004:\tbx\tlr\n\n00200100 <leaf>:\n  200100:\tbx\tlr\n  200104:\tb.w\t400000 <xipfunc>\n\n'

expect "(b) blx rN outside the allowed list" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tblx\tr3\n  200002:\tbx\tlr\n\n'"$LEAF"

expect "(b2) bx rN (not lr) outside the allowed list" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbx\tr2\n\n'"$LEAF"

expect "ok: Thumb-2 single-register return" 0 \
"$XIPF"'00200000 <root>:\n  200000:\tpush\t{lr}\n  200002:\tldr.w\tpc, [sp], #4\n\n'"$LEAF"

expect "non-return load via sp" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tldr.w\tpc, [sp, #4]\n\n'"$LEAF"
expect "(b3) ldr pc outside the allowed list" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tldr.w\tpc, [r3, #4]\n\n'"$LEAF"

expect "ok: indirect call in an allowed function, destination checked as root" 0 \
"$XIPF"'00200000 <root>:\n  200000:\tbl\t200200 <printer>\n  200004:\tbx\tlr\n\n00200200 <printer>:\n  200200:\tblx\tr3\n  200202:\tbx\tlr\n\n00200300 <sink>:\n  200300:\tbx\tlr\n\n' root sink

expect "(b4) the allowed indirect destination itself calls XIP" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbx\tlr\n\n00200300 <sink>:\n  200300:\tbl\t400000 <xipfunc>\n\n' root sink

expect "(c) conditional short tail call into XIP" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tcmp\tr0, #0\n  200002:\tbeq.n\t400000 <xipfunc>\n  200004:\tbx\tlr\n\n'"$LEAF"

expect "(c2) conditional wide branch into XIP" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbhi.w\t400010 <xipfunc+0x10>\n  200004:\tbx\tlr\n\n'"$LEAF"

expect "(c3) cbz into XIP" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tcbz\tr0, 400000 <xipfunc>\n  200002:\tbx\tlr\n\n'"$LEAF"

expect "missing root is an error, not a pass" 2 \
"$XIPF$LEAF"

# The pre-level0 chain: a task calls main, main calls a couple of things and
# then platform_init, which calls level0 first; everything after those calls
# runs with XIP mapped.
TASK='00200400 <task>:\n  200400:\tbl\t200500 <main>\n  200404:\tbl\t400000 <xipfunc>\n\n'
PINIT='00200600 <pinit>:\n  200600:\tbl\t200700 <level0>\n  200604:\tbl\t400010 <xipfunc+0x10>\n  200608:\tbx\tlr\n\n'
L0='00200700 <level0>:\n  200700:\tbl\td509 <HAL_Foo>\n  200704:\tbx\tlr\n\n'
UNTIL="task:main main:pinit pinit:level0"

expect "ok: bounded chain, XIP calls only after each bound" 0 \
"$XIPF"'00200500 <main>:\n  200500:\tbl\t200100 <leaf>\n  200504:\tbl\t200600 <pinit>\n  200508:\tbl\t400000 <xipfunc>\n  20050c:\tblx\tr3\n\n'"$LEAF$TASK$PINIT$L0" task

expect "(d) main calls XIP before platform_init" 1 \
"$XIPF"'00200500 <main>:\n  200500:\tbl\t400000 <xipfunc>\n  200504:\tbl\t200600 <pinit>\n\n'"$LEAF$TASK$PINIT$L0" task

expect "(d2) an indirect call before the bound" 1 \
"$XIPF"'00200500 <main>:\n  200500:\tblx\tr3\n  200502:\tbl\t200600 <pinit>\n\n'"$LEAF$TASK$PINIT$L0" task

expect "(d3) a bounded function that never reaches its callee fails" 1 \
"$XIPF"'00200500 <main>:\n  200500:\tbl\t200100 <leaf>\n  200504:\tbx\tlr\n\n'"$LEAF$TASK$PINIT$L0" task

expect "(d4) level0 itself still checked through the chain" 1 \
"$XIPF"'00200500 <main>:\n  200500:\tbl\t200600 <pinit>\n\n'"$LEAF$TASK$PINIT"'00200700 <level0>:\n  200700:\tbl\t400000 <xipfunc>\n\n' task

UNTIL=""
OPTIONAL="absent_task"
expect "ok: a missing optional root is skipped" 0 \
"$XIPF"'00200000 <root>:\n  200000:\tbx\tlr\n\n'"$LEAF"

OPTIONAL="leaf2"
expect "(e) a present optional root is checked" 1 \
"$XIPF"'00200000 <root>:\n  200000:\tbx\tlr\n\n00200100 <leaf2>:\n  200100:\tb.w\t400000 <xipfunc>\n\n'
OPTIONAL=""

if [ "$fails" -ne 0 ]; then
    echo "check_boot_placement_test: $fails FAILED"
    exit 1
fi
echo "check_boot_placement_test: all passed"
