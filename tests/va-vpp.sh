#!/bin/sh
# va-vpp.sh — build and run the video processing checks on the board (no browser needed).
#
#   tests/va-vpp.sh [workdir]                        workdir defaults to /dev/shm/va-vpp-test (RAM, not the card)
#
# What it does:
#   1. builds tests/vpp-blit-test.c (+ src/vpp.c) and tests/va-vpp.c
#   2. runs the pixel checks (no hardware)
#   3. runs va-vpp four times:
#        RKVA_VPP=1                                  every stage (see the head of tests/va-vpp.c)
#        RKVA_VPP unset, --type=gpu-process          posing as Chromium's GPU process: offered, menu and one clear
#        RKVA_VPP unset                              any other client: not offered, the menu is the one of 5.0.0
#        RKVA_VPP=0,     --type=gpu-process          switched off: not offered to Chromium either
#   4. runs tests/va-import-surfaces.sh with RKVA_VPP=1: its pool stage then clears every pooled surface before a
#      picture is decoded into it, as Chromium 160 does, and the pictures must come out as before
#
# Environment:
#   LIBVA_DRIVER_NAME    default rockchip
#   LIBVA_DRIVERS_PATH   set it to the directory of an uninstalled rockchip_drv_video.so to test that build
#   RK_VAAPI_LOG         a file: the driver's own log of the runs (look for "vpp:")
#   VA_DRM_NODE          the DRM node va-vpp opens (default: the first render node that gives a VA display)
#   VPP_NO_IMPORT=1      leave step 4 out
#   CC                   compiler (default cc)
#
# Expected: every check line "ok", "PASS: 0 failures" after each run and "ALL PASS" at the end, exit status 0; on the
# board one line fails (below).  What a run could not check is named after "not run:" on its PASS line and again on
# the last line.  With the 5.0.0 driver, which has no video processing: the first run stops at "FAIL: VAProfileNone
# is not listed", the second fails the same way, the two "not offered" runs pass; "SOME CHECKS FAILED", exit status 1.
#
# On the board (RK3588, real MPP) one line fails, in the RKVA_VPP=1 run only: "open file descriptors: 9 before, 10
# after" (2026-12-07 and 2026-12-16, KNOWN-ISSUES KI-25), so the script ends "SOME CHECKS FAILED", exit status 1.  The
# extra descriptor is MPP's log socket: MPP logs through syslog, the first decoder of the process opens the socket and
# it stays open.  va-vpp counts right after vaInitialize, before any decoder exists; the other three runs make no
# decoder and pass the count.  It is not a leak of the driver, but while that line fails a real leak can hide behind
# it: every other line must pass, and a count that grows by more than one is a leak.  (A fix for the test: take the
# first count after one decoder has been made and destroyed, or leave sockets out of it.)
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-/dev/shm/va-vpp-test}
cc=${CC:-cc}
export LIBVA_DRIVER_NAME="${LIBVA_DRIVER_NAME:-rockchip}"
mkdir -p "$work"
rc=0
skipped=""

echo "== build in $work"
$cc -O2 -Wall -o "$work/vpp-blit-test" "$here/tests/vpp-blit-test.c"       # src/vpp.c is compiled into it
$cc -O2 -Wall -o "$work/va-vpp" "$here/tests/va-vpp.c" -lva -lva-drm -lpthread

echo "== pixel checks"
if "$work/vpp-blit-test" > "$work/vpp-blit-test.log" 2>&1; then tail -n 1 "$work/vpp-blit-test.log"
else grep -v '^ok' "$work/vpp-blit-test.log" || true; rc=1; fi

run() {     # run <RKVA_VPP value, or - for unset> [va-vpp options]: output to the terminal and to a log
    v=$1; shift
    st=0
    if [ "$v" = - ]; then ( unset RKVA_VPP; exec "$work/va-vpp" "$@" ) > "$work/last-run.log" 2>&1 || st=$?
    else RKVA_VPP=$v "$work/va-vpp" "$@" > "$work/last-run.log" 2>&1 || st=$?; fi
    cat "$work/last-run.log"
    if [ "$st" = 77 ]; then echo "could not run: no VA display"; rc=1
    elif [ "$st" != 0 ]; then rc=1; fi
    s=$(sed -n 's/^PASS: .*(not run: \(.*\))$/\1/p; s/^FAIL: .*(not run: \(.*\))$/\1/p' "$work/last-run.log")
    [ -z "$s" ] || skipped="$skipped [$s]"
}
echo "== RKVA_VPP=1: every stage"
run 1
echo "== RKVA_VPP unset, a command line with --type=gpu-process: offered"
run - --type=gpu-process --menu-only
echo "== RKVA_VPP unset, any other client: not offered"
run - --expect-absent
echo "== RKVA_VPP=0, a command line with --type=gpu-process: not offered"
run 0 --type=gpu-process --expect-absent

if [ -z "${VPP_NO_IMPORT:-}" ]; then
    echo "== decoding into cleared surfaces: tests/va-import-surfaces.sh with RKVA_VPP=1"
    if RKVA_VPP=1 sh "$here/tests/va-import-surfaces.sh" "$work/import" > "$work/import.log" 2>&1; then :; else rc=1; fi
    cat "$work/import.log"
    s=$(sed -n 's/^ALL PASS -- not run:\(.*\)$/\1/p; s/^SOME CHECKS FAILED -- not run:\(.*\)$/\1/p' "$work/import.log")
    [ -z "$s" ] || skipped="$skipped$s"
    if grep -q "every pooled surface is cleared before decoding" "$work/import.log"; then :
    else echo "FAIL: the pool stage did not clear its surfaces (the driver did not offer video processing to it)"; rc=1; fi
else
    echo "== decoding into cleared surfaces: not run (VPP_NO_IMPORT is set)"
    skipped="$skipped [decoding into cleared surfaces]"
fi

if [ "$rc" = 0 ]; then echo "ALL PASS${skipped:+ -- not run:$skipped}"; else echo "SOME CHECKS FAILED${skipped:+ -- not run:$skipped}"; fi
exit "$rc"
