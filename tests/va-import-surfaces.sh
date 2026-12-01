#!/bin/sh
# va-import-surfaces.sh — build and run the imported-surface checks on the board (no browser needed).
#
#   tests/va-import-surfaces.sh [workdir]            workdir defaults to /dev/shm/va-import-test (RAM, not the card)
#
# What it does:
#   1. builds tests/import-desc-test.c (+ src/import.c) and tests/va-import-surfaces.c
#   2. runs the descriptor checks (no hardware)
#   3. makes four 8-frame 1920x1080 clips with ffmpeg if they are not there yet: VP9 and VP8 8-bit, two VP9 10-bit
#   4. runs va-import-surfaces on the 8-bit pair (VP9 then VP8: a decoder of another codec re-created over the same
#      client buffers, and over the driver's own exported buffers as Chromium does) and on the 10-bit pair
# AV1 is not covered here (see the head of tests/va-import-surfaces.c): the browser run is the check for it.
#
# Environment:
#   LIBVA_DRIVER_NAME    default rockchip
#   LIBVA_DRIVERS_PATH   set it to the directory of an uninstalled rockchip_drv_video.so to test that build
#   RK_VAAPI_LOG         a file: the driver's own log of the run (look for "imported from client fd")
#   IMPORT_HEAP          the dma-heap the test allocates from (default /dev/dma_heap/system-uncached, then system)
#   CC                   compiler (default cc)
#
# Expected with the fix: every check line "ok", "PASS: 0 failures" after each run and "ALL PASS" at the end, exit
# status 0.  What a run could not check is named after "not run:" on its PASS line and again on the last line.  With
# the 4.0.0 driver: "FAIL: 0 of 8 client buffers hold the decoded picture", "FAIL: 0 of 7 re-imported buffers show the
# second clip; 7 still show the FIRST clip (the stale-picture bug)" and one "accepted" FAIL per reject case;
# "SOME CHECKS FAILED", exit status 1.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-/dev/shm/va-import-test}
cc=${CC:-cc}
export LIBVA_DRIVER_NAME="${LIBVA_DRIVER_NAME:-rockchip}"
mkdir -p "$work"
rc=0

echo "== build in $work"
$cc -O2 -Wall -I"$here/src" -o "$work/import-desc-test" "$here/tests/import-desc-test.c" "$here/src/import.c"
$cc -O2 -Wall -o "$work/va-import-surfaces" "$here/tests/va-import-surfaces.c" -lva -lva-drm

echo "== descriptor checks"
if "$work/import-desc-test" > "$work/import-desc-test.log" 2>&1; then tail -n 1 "$work/import-desc-test.log"
else grep -v '^ok' "$work/import-desc-test.log" || true; rc=1; fi

clip() {    # clip <file> <lavfi source> <encoder> <pixel format> [extra ffmpeg options]
    f=$1; src=$2; enc=$3; pix=$4; shift 4
    [ -s "$work/$f" ] && return 0
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src=size=1920x1080:rate=30" -frames:v 8 \
        -c:v "$enc" -pix_fmt "$pix" -b:v 4M -auto-alt-ref 0 -lag-in-frames 0 "$@" "$work/$f"
}
echo "== clips"
clip a-vp9.ivf testsrc2   libvpx-vp9 yuv420p
clip b-vp8.ivf mandelbrot libvpx     yuv420p
ten=1
clip a10-vp9.ivf testsrc2   libvpx-vp9 yuv420p10le -profile:v 2 || ten=0
clip b10-vp9.ivf mandelbrot libvpx-vp9 yuv420p10le -profile:v 2 || ten=0
ls -l "$work"/*.ivf

skipped=""
run() {     # run <clip A> <clip B>: the test's output goes to the terminal and to a log the summary is taken from
    "$work/va-import-surfaces" "$1" "$2" > "$work/last-run.log" 2>&1 || rc=1
    cat "$work/last-run.log"
    s=$(sed -n 's/^PASS: .*(not run: \(.*\))$/\1/p; s/^FAIL: .*(not run: \(.*\))$/\1/p' "$work/last-run.log")
    [ -z "$s" ] || skipped="$skipped [$s]"
}
echo "== 8-bit: VP9, then VP8 over the same client buffers"
run "$work/a-vp9.ivf" "$work/b-vp8.ivf"

if [ "$ten" = 1 ] && [ -z "${RKVA_HIDE_10BIT+x}" ]; then
    echo "== 10-bit: two VP9 profile 2 clips (P010 surfaces; the NV15 -> P010 conversion writes the client's buffers)"
    run "$work/a10-vp9.ivf" "$work/b10-vp9.ivf"
else
    echo "== 10-bit: not run (no 10-bit clips, or RKVA_HIDE_10BIT is set)"
    skipped="$skipped [the whole 10-bit pair]"
fi

if [ "$rc" = 0 ]; then echo "ALL PASS${skipped:+ -- not run:$skipped}"; else echo "SOME CHECKS FAILED${skipped:+ -- not run:$skipped}"; fi
exit "$rc"
