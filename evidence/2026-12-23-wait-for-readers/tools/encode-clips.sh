#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 defcom5-rockchip
# encode-clips.sh OUTDIR: the five 20 s 4K60 test clips of these runs, from gen_tearclip.py (1200 frames each).
# The commands the clips were made with (FFmpeg 8.0.1 on an x86-64 PC), put in one script with the paths made relative.
# The VP9 Profile 2 line adds the setparams filter: FFmpeg 8 drops -color_primaries and -color_trc for libvpx-vp9, so
# without it a clip made by this script would be tagged SDR (the original clip carries the HDR10 tags).
set -euo pipefail
C=${1:-.}; mkdir -p "$C"; G=$(dirname "$0")/gen_tearclip.py; N=1200
HDR="-color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc"
y4m() { python3 "$G" $N 3840 2160 "$1"; }
FF="ffmpeg -hide_banner -loglevel error -y -f yuv4mpegpipe -i -"
y4m 10 | $FF -vf setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc:range=tv \
	-c:v libvpx-vp9 -profile:v 2 -pix_fmt yuv420p10le -deadline realtime -cpu-used 8 -row-mt 1 -tile-columns 2 -threads 8 \
	-b:v 30M -maxrate 40M -bufsize 60M -g 120 $HDR -color_range tv "$C/tear-vp9p2-hdr10-4k60.mkv"
y4m 8 | $FF -c:v libvpx-vp9 -profile:v 0 -pix_fmt yuv420p -deadline realtime -cpu-used 8 -row-mt 1 -tile-columns 2 -threads 8 \
	-b:v 30M -maxrate 40M -bufsize 60M -g 120 "$C/tear-vp9p0-sdr-4k60.mkv"
y4m 8 | $FF -c:v libx264 -preset ultrafast -profile:v high -level 5.2 -pix_fmt yuv420p -b:v 40M -maxrate 50M -bufsize 80M -g 120 -bf 2 \
	"$C/tear-h264-sdr-4k60.mkv"
y4m 10 | $FF -c:v libx265 -preset ultrafast -pix_fmt yuv420p10le -b:v 40M \
	-x265-params log-level=error:keyint=120:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:hdr10=1 $HDR "$C/tear-hevc10-hdr10-4k60.mkv"
y4m 10 | $FF -c:v libsvtav1 -preset 12 -pix_fmt yuv420p10le -b:v 30M -g 120 \
	-svtav1-params color-primaries=9:transfer-characteristics=16:matrix-coefficients=9 $HDR "$C/tear-av1-10-hdr10-4k60.mkv"
