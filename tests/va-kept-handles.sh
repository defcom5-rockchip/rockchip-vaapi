#!/bin/sh
# va-kept-handles.sh — build and run tests/va-kept-handles.c on the board (no display needed).
#
#   tests/va-kept-handles.sh [workdir]              workdir defaults to /dev/shm/va-kept-test (RAM, not the card)
#
# What it does:
#   1. builds tests/va-kept-handles.c
#   2. makes three 1920x1080 clips with ffmpeg if they are not there yet: a plain 8-frame VP9 one, and a 48-frame VP9
#      and VP8 one encoded in two passes with alternate reference frames, so that they contain hidden frames
#   3. runs the test on the plain clip with both hidden ones
#
# Environment:
#   LIBVA_DRIVER_NAME    default rockchip
#   LIBVA_DRIVERS_PATH   set it to the directory of an uninstalled rockchip_drv_video.so to test that build
#   RK_VAAPI_LOG         a file: the driver's own log of the run (look for "zero-copy:")
#   KEPT_EXPECT_ZC       1 (default): pass --expect-zero-copy, i.e. demand that a client that exports and syncs every
#                        picture gets zero-copy when the rule says so.  Right for 1920-wide VP9 and VP8 on RK3588,
#                        whose MPP strides are multiples of 64.  0: report those as notes (use it with RKVA_ZERO_COPY=0)
#   CC                   compiler (default cc)
#
# Expected: every line "ok", last line "PASS: 0 failures", exit status 0.  The 5.0.0 driver fails the kept, reconfig,
# kept+sync, export, no sync and parked stages.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-/dev/shm/va-kept-test}
cc=${CC:-cc}
export LIBVA_DRIVER_NAME="${LIBVA_DRIVER_NAME:-rockchip}"
mkdir -p "$work"

echo "== build in $work"
$cc -O2 -Wall -o "$work/va-kept-handles" "$here/tests/va-kept-handles.c" -lva -lva-drm

echo "== clips"
src="testsrc2=size=1920x1080:rate=30"
[ -s "$work/a-vp9.ivf" ] || ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -frames:v 8 \
    -c:v libvpx-vp9 -pix_fmt yuv420p -b:v 4M -auto-alt-ref 0 -lag-in-frames 0 "$work/a-vp9.ivf"
hidden() {  # hidden <file> <encoder>: two passes, or libvpx places no alternate reference frames in so short a clip
    [ -s "$work/$1" ] && return 0
    for pass in 1 2; do
        ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -frames:v 48 -c:v "$2" -pix_fmt yuv420p -b:v 2M \
            -auto-alt-ref 1 -lag-in-frames 16 -g 48 -pass $pass -passlogfile "$work/pass-$1" -f ivf \
            "$( [ $pass = 1 ] && echo /dev/null || echo "$work/$1" )"
    done
}
hidden h-vp9.ivf libvpx-vp9
hidden h-vp8.ivf libvpx
ls -l "$work"/*.ivf

flag=""; [ "${KEPT_EXPECT_ZC:-1}" = 1 ] && flag="--expect-zero-copy"
echo "== va-kept-handles $flag"
"$work/va-kept-handles" $flag "$work/a-vp9.ivf" "$work/h-vp9.ivf" "$work/h-vp8.ivf"
