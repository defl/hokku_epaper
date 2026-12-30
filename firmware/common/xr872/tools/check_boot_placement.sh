#!/bin/bash
# Fail the build if anything reachable from the pre-XIP boot path lives in XIP.
#
# From tenRabbits' Bigme F7 Pro port (Dmitry Novikov), shared by the XR872 screens.
#
# platform_init_level0 (common/xr872/hokku_app.c) runs the early rescue hatch,
# arms the A/B rollback (or a trial's ROM-on-reset guard and boot cfg check)
# BEFORE HAL_Xip_Init maps the XIP window. Any code it reaches that the
# linker placed in XIP (VMA >= 0x400000) would fault on exactly the boot path
# whose job is to survive a broken image — and only on hardware. This walks the
# call graph of the linked image and rejects any such callee.
#
# The same holds for the application code that runs before level0: the SDK's
# main task (main_task) calls the app's main(), which runs a few calls before
# platform_init(), which calls platform_init_level0 first. Those functions are
# walked only up to and including their call to the next one (CBP_UNTIL,
# "function:callee"): everything after that call runs with XIP mapped.
#
# How targets are classified — by ADDRESS, never by objdump's <sym+off> label:
#   - every direct branch (b, bl, blx #imm, b.w/b.n, conditional bXX[.w/.n],
#     cbz/cbnz) is decoded to its target address;
#   - a target inside the current function is local control flow: ignored;
#   - >= 0x400000 (XIP): FAIL, whatever the label says;
#   - <  0x40000  (mask ROM): a leaf, not followed (see limits below);
#   - otherwise (SRAM): resolved to the function that contains the address (by
#     the function boundaries objdump prints) and followed.
# Indirect control transfers (blx rN, bx rN other than bx lr, ldr pc / mov pc)
# in any reached function FAIL, unless the function is in INDIRECT_OK below with
# a note on where its pointer goes; that destination is then added as a root.
#
# Why a check of the linked result rather than marking functions __sram_text:
# project code is already linked to SRAM by default here (only the libraries and
# objects in the SDK's .xip rule go to XIP), so the attribute would not change
# placement — and it would not catch the real risk, an SDK callee that sits in
# XIP (HAL_WDG_Reboot, hal_wdg.o, is one). This sees every direct callee.
#
# Limits (honest):
#   - ROM is not followed. Mask-ROM functions reach patchable code through the
#     ROM's RAM function table (.ram_table) — those pointers are not covered;
#     the ROM calls on this path are plain HAL/OS primitives.
#   - Interrupt handlers and other tasks that may run during the window are not
#     roots; the hatch busy-waits (no yield to idle) to keep that set small.
#   - Reset_Handler, the C runtime start-up and __wrap_main (SDK start-up,
#     before the scheduler) are not walked: they hold indirect calls (memcpy
#     through a register, constructor tables) this check cannot resolve.
#   - Function pointers held in data are seen only where an indirect branch is.
#   - A bounded function is cut at its FIRST direct branch to the callee;
#     code the compiler moved above that call is checked, code below is not.
#
# Usage: check_boot_placement.sh <image.axf> [root_function ...]
#   default roots: platform_init_level0, main and platform_init (bounded, see
#   CBP_UNTIL), main_task when the image has it, plus the INDIRECT_OK
#   destinations.
#   CBP_UNTIL="f:g ...": walk f only up to and including its first direct
#   branch to g; an f that never branches to g fails the check.
#   CBP_DISASM=<file>: read that `objdump -d` text instead of running objdump
#   (used by check_boot_placement_test.sh with synthetic input).
#   CBP_VERBOSE=1: list every reached function.
set -e
set -o pipefail

# Functions allowed to contain an indirect call, and where it goes (the
# destination is added as a root, so it is checked too). "function:destination".
#   __wrap_printf -> stdout_write: the SDK's stdio write hook, installed by
#   stdout_init() before main (stdio_set_write).
INDIRECT_OK="${CBP_INDIRECT_OK:-__wrap_printf:stdout_write}"

# Pre-level0 chain, each cut at its call to the next (see the header).
UNTIL="${CBP_UNTIL-main_task:main main:platform_init platform_init:platform_init_level0}"

AXF="$1"
shift || true
OBJDUMP="${OBJDUMP:-arm-none-eabi-objdump}"

die() { echo "check_boot_placement: $*" >&2; exit 2; }

# OPTIONAL: roots skipped (with a note) when the image does not have them.
if [ $# -gt 0 ]; then
    ROOTS="$*"
    OPTIONAL="${CBP_OPTIONAL_ROOTS-}"
else
    ROOTS="platform_init_level0 main platform_init"
    for pair in $INDIRECT_OK; do ROOTS="$ROOTS ${pair#*:}"; done
    OPTIONAL="${CBP_OPTIONAL_ROOTS-main_task}"
fi

if [ -n "$CBP_DISASM" ]; then
    [ -f "$CBP_DISASM" ] || die "no such file: $CBP_DISASM"
    disasm() { cat "$CBP_DISASM"; }
else
    [ -f "$AXF" ] || die "no such file: $AXF"
    command -v "$OBJDUMP" >/dev/null 2>&1 || die "objdump not found: $OBJDUMP (set OBJDUMP=...)"
    # The builder's binutils can apply .xip ARM mapping symbols to .text at
    # matching section offsets. It then decodes the middle of Thumb-2 udiv
    # instructions as calls (or hides real calls as data). Start a fresh
    # decoder for each section; retain both sets of function boundaries.
    disasm() {
        "$OBJDUMP" -d -j .text --no-show-raw-insn "$AXF"
        "$OBJDUMP" -d -j .xip --no-show-raw-insn "$AXF"
    }
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
disasm > "$TMP/dis"
# Function boundaries, sorted by address (objdump prints sections in file
# order, XIP before SRAM; headers carry zero-padded 8-digit addresses, so a
# plain text sort is an address sort).
grep -E '^[0-9a-f]{8} <[^>]+>:$' "$TMP/dis" | sort > "$TMP/funcs" || true
[ -s "$TMP/funcs" ] || die "no functions in the disassembly"

# Plain POSIX awk: the builder image has mawk (no strtonum, no hex literals),
# so hex is parsed by hand and the limits are given in decimal. Pass 1 reads the
# sorted function table, pass 2 the instructions (each attributed to the
# function containing its address).
awk -v roots="$ROOTS" -v optional="$OPTIONAL" -v untilpairs="$UNTIL" -v okpairs="$INDIRECT_OK" \
    -v xip=4194304 -v rom=262144 -v verbose="${CBP_VERBOSE:-0}" '
    function hex(s,    i, v) {
        v = 0
        for (i = 1; i <= length(s); i++)
            v = v * 16 + index("0123456789abcdef", substr(s, i, 1)) - 1
        return v
    }
    # Index of the function containing address a (binary search), or 0.
    function owner(a,    lo, hi, mid) {
        if (nf == 0 || a < fstart[1]) return 0
        lo = 1; hi = nf
        while (lo < hi) {
            mid = int((lo + hi + 1) / 2)
            if (fstart[mid] <= a) lo = mid; else hi = mid - 1
        }
        return lo
    }
    BEGIN {
        k = split(okpairs, pp, " ")
        for (i = 1; i <= k; i++) { split(pp[i], kv, ":"); okfn[kv[1]] = kv[2] }
        k = split(untilpairs, pp, " ")
        for (i = 1; i <= k; i++) { split(pp[i], kv, ":"); untilfn[kv[1]] = kv[2] }
        nf = 0; ni = 0
    }
    # Pass 1: sorted function table, "0020276c <name>:"
    FNR == NR {
        name = $2; gsub(/[<>:]/, "", name)
        nf++; fstart[nf] = hex($1); fname[nf] = name
        if (!(name in fidx)) fidx[name] = nf
        next
    }
    # Pass 2 — instruction: "  2023c4:<TAB>bl<TAB>2023c4 <main>"
    /^ *[0-9a-f]+:\t/ {
        k = split($0, t, "\t")
        if (k < 2) next
        mn = t[2]; ops = (k >= 3) ? t[3] : ""
        pc = t[1]; gsub(/[ :]/, "", pc)
        kind = ""
        if (mn ~ /^b(l|lx)?(eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?(\.w|\.n)?$/ && ops ~ /^[0-9a-f]+/) {
            split(ops, o, " "); kind = "d"; tgt = hex(o[1])
        } else if (mn ~ /^cbn?z(\.n)?$/) {
            sub(/^[^,]*, */, "", ops); split(ops, o, " "); kind = "d"; tgt = hex(o[1])
        } else if ((mn ~ /^blx/ || mn ~ /^bx/) && ops !~ /^lr/) {
            kind = "i"
        } else if (mn == "ldr.w" && ops ~ /^pc, *\[sp\], *#4$/) {
            # Thumb-2 single-register pop {pc}: a normal stack return.
            kind = ""
        } else if ((mn ~ /^ldr/ || mn ~ /^mov/) && ops ~ /^pc,/) {
            kind = "i"
        }
        if (kind != "") {
            ni++; ifn[ni] = owner(hex(pc)); ipc[ni] = pc; ikind[ni] = kind; itgt[ni] = tgt
            itxt[ni] = mn " " ops
        }
    }
    END {
        for (i = 1; i <= ni; i++) { f = ifn[i]; cnt[f]++; ins[f, cnt[f]] = i }
        qn = split(roots, rq, " "); n = 0
        for (i = 1; i <= qn; i++) {
            if (!(rq[i] in fidx)) { printf "check_boot_placement: root %s not found\n", rq[i]; exit 2 }
            f = fidx[rq[i]]
            if (!(f in seen)) { seen[f] = 1; q[++n] = f }
        }
        qn = split(optional, rq, " ")
        for (i = 1; i <= qn; i++) {
            if (!(rq[i] in fidx)) { printf "check_boot_placement: note: optional root %s not in the image\n", rq[i]; continue }
            f = fidx[rq[i]]
            if (!(f in seen)) { seen[f] = 1; q[++n] = f }
            roots = roots " " rq[i]
        }
        head = 1; bad = 0
        while (head <= n) {
            f = q[head++]
            if (verbose) printf "  reached %s @0x%x\n", fname[f], fstart[f]
            fend = (f < nf) ? fstart[f + 1] : fstart[f] + 1048576
            if (fstart[f] >= xip) {
                printf "check_boot_placement: FAIL %s @0x%x is in XIP\n", fname[f], fstart[f]
                bad = 1; continue
            }
            # Bounded function: only up to and including its first direct
            # branch to the next function of the chain.
            lim = cnt[f] + 0
            if (fname[f] in untilfn) {
                g = untilfn[fname[f]]
                lim = 0
                if (g in fidx) {
                    for (j = 1; j <= cnt[f] && lim == 0; j++) {
                        i = ins[f, j]
                        if (ikind[i] == "d" && itgt[i] == fstart[fidx[g]]) lim = j
                    }
                }
                if (lim == 0) {
                    printf "check_boot_placement: FAIL %s never branches to %s (CBP_UNTIL)\n", fname[f], g
                    bad = 1; continue
                }
                if (verbose) printf "  %s walked up to its call to %s\n", fname[f], g
            }
            for (j = 1; j <= lim; j++) {
                i = ins[f, j]
                if (ikind[i] == "i") {
                    if (!(fname[f] in okfn)) {
                        printf "check_boot_placement: FAIL indirect transfer \"%s\" in %s @0x%s (not in INDIRECT_OK)\n", itxt[i], fname[f], ipc[i]
                        bad = 1
                    }
                    continue
                }
                a = itgt[i]
                if (a >= fstart[f] && a < fend) continue            # local control flow
                if (a >= xip) {
                    printf "check_boot_placement: FAIL %s @0x%s branches to XIP 0x%x (%s)\n", fname[f], ipc[i], a, itxt[i]
                    bad = 1; continue
                }
                if (a < rom) continue                                # mask ROM: leaf
                g = owner(a)
                if (g == 0) {
                    printf "check_boot_placement: FAIL %s @0x%s branches to 0x%x outside any function\n", fname[f], ipc[i], a
                    bad = 1; continue
                }
                if (!(g in seen)) { seen[g] = 1; q[++n] = g }
            }
        }
        if (bad) exit 1
        printf "check_boot_placement: OK - %d functions reachable from %s; none in XIP, no unlisted indirect calls\n", n, roots
    }' "$TMP/funcs" "$TMP/dis"
