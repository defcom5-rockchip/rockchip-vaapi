#!/bin/sh
# The test clips: FFmpeg's testsrc2 pattern, 2 s at 30 fps, 4:2:0, made with FFmpeg 8.0 on a PC.
src() { echo "testsrc2=size=$1:rate=30:duration=2"; }
for s in 1280x720 1920x1080 2560x1440 3840x2160 854x480 426x240 1366x768 1998x1080 2558x1440; do   # 10-bit AV1, SVT-AV1 2.3.0, no film grain
	ffmpeg -v error -y -f lavfi -i "$(src $s)" -pix_fmt yuv420p10le -c:v libsvtav1 -preset 10 -svtav1-params film-grain=0 "t-$s.mkv"
done
for s in 2560x1440 854x480; do
ffmpeg -v error -y -f lavfi -i "$(src $s)" -pix_fmt yuv420p10le -c:v libx265 -preset ultrafast h-$s.mkv    # HEVC Main 10
ffmpeg -v error -y -f lavfi -i "$(src $s)" -pix_fmt yuv420p10le -c:v libvpx-vp9 -profile:v 2 -deadline realtime \
	-cpu-used 8 -b:v $([ $s = 854x480 ] && echo 2M || echo 8M) v-$s.mkv                                                                            # VP9 Profile 2
done
ffmpeg -v error -y -f lavfi -i "$(src 1920x1080)" -pix_fmt yuv420p -c:v libsvtav1 -preset 10 a8-1920x1080.mkv     # 8-bit AV1
