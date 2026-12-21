#!/bin/bash
# Every frame of a clip decoded through FFmpeg's VA-API path, as per-frame md5, against FFmpeg's software decoder
# (libdav1d for AV1).
# usage: check.sh <clip without .mkv> <label> [folder with a librga.so.2 to load instead of the system's]
# LIBVA_DRIVERS_PATH picks the driver under test; RKVA_RGA_P010=0 forces the CPU repack.
c=$1 lab=$2 rga=${3:-}
col(){ grep -v '^#' "$1" | awk -F', *' '{print $6}'; }
case $(ffprobe -v error -show_entries stream=pix_fmt -of csv=p=0 "$c.mkv") in
	yuv420p10le) dl=p010le out=yuv420p10le ;;
	*)           dl=nv12   out=yuv420p ;;
esac
[ -f "sw-$c.md5" ] || ffmpeg -nostdin -y -v error -i "$c.mkv" -an -pix_fmt $out -f framemd5 "sw-$c.md5"
LD_LIBRARY_PATH=$rga RK_VAAPI_LOG="$PWD/log-$c-$lab.txt" ffmpeg -nostdin -y -v error -hwaccel vaapi -hwaccel_output_format vaapi \
	-i "$c.mkv" -an -vf hwdownload,format=$dl,format=$out -f framemd5 "hw-$c-$lab.md5"
same=$(paste -d' ' <(col "sw-$c.md5") <(col "hw-$c-$lab.md5") | awk '$1==$2' | wc -l)
echo "$c $lab: $same/$(col "sw-$c.md5" | wc -l) frames equal to software  [$(grep -o 'copied=[0-9]' "log-$c-$lab.txt" | sort | uniq -c | tr -s ' ' | tr '\n' ' ')]"
grep -h -o 'rga: [^(]*' "log-$c-$lab.txt" | sort -u
