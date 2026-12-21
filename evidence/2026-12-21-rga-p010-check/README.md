# 2026-12-21: the RGA 10-bit check of 6.0.0 on the board (KI-28, issue #4)

Board: Orange Pi 5 Plus, a Plaid Pi Plus 8.5 test image (8.5 with one more Ethernet fix in its kernel; kernel
6.1.191-vendor-rk35xx, MPP 1.5.0 +pd36, librga2 2.2.0+git20260725.26a50ef, FFmpeg 8.0.1, `vgem` loaded). The FFmpeg runs
between 01:15 and 02:45 UTC, through FFmpeg's VA-API path (`-hwaccel vaapi`, frames downloaded with `hwdownload`),
headless.

Drivers: 5.5.0 as installed by its package (the reference), and 6.0.0's `rockchip_drv_video.so` taken from the
`rockchip-vaapi_6.0.0-1_arm64.deb` built from this release's source (sha256 of the .so `5cd8fff1…`), loaded without
installing it (`LIBVA_DRIVERS_PATH`); `vainfo` names it `6.0.0 Number Nine "Imagine 128" (defcom5)`. Two earlier builds
of 6.0.0 ran the same checks with the same results except for section 3 of `results.txt`: the first (.so `a61a5934…`),
before the review fixes, and one with the review fixes but without the last one-line change (.so `ca2b4043…`); the
review fixes changed when the check decides and which pictures may take the RGA, not the check.

The librga of issue #4: Rockchip's prebuilt `librga.so` of api 1.10.3 (airockchip/librga commit 31e5e71,
`libs/Linux/gcc-aarch64/librga.so`), loaded as `librga.so.2` with `LD_LIBRARY_PATH` in place of the image's. The
issue's log names `1.10.3_[2]`; this one is `1.10.3_[1]`.

Clips (`make-clips.sh`): FFmpeg's `testsrc2` pattern, 60 frames each — 10-bit AV1 at 1280x720, 1920x1080, 2560x1440 and
3840x2160, and at 854x480, 426x240, 1366x768, 1998x1080 and 2558x1440 (widths that are not a multiple of 4); 10-bit
HEVC (Main 10) and VP9 (Profile 2) at 2560x1440 and 854x480; 8-bit AV1 at 1920x1080.

Method (`check.sh`): every frame of the hardware decode as an md5 (`-f framemd5`), compared with FFmpeg's software
decoder (libdav1d for AV1) frame by frame; the driver's log (`RK_VAAPI_LOG`) gives the copy lane of each picture and the
check's verdict; `dmesg` was counted before and after. Output: `results.txt`. The two frames were taken with

    ffmpeg -nostdin -y -v error -hwaccel vaapi -hwaccel_output_format vaapi -i t-2560x1440.mkv -an \
        -vf "hwdownload,format=p010le,select=eq(n\,10),scale=640:-2" -frames:v 1 -map_metadata -1 -fflags +bitexact <png>

## Results

| Driver | librga | 10-bit AV1 720p / 1080p / 1440p / 2160p | 10-bit HEVC 1440p | 10-bit VP9 1440p | Lane |
| --- | --- | --- | --- | --- | --- |
| 5.5.0 | image's | 60 / 60 / 60 / 60 of 60 | – | – | RGA |
| 5.5.0 | 1.10.3 | – / – / 0 / 0 of 60 | 0 of 60 | 0 of 60 | RGA |
| 6.0.0 | image's | 60 / 60 / 60 / 60 of 60 | 60 of 60 | 60 of 60 | RGA |
| 6.0.0 | 1.10.3 | – / – / 60 / 60 of 60 | 60 of 60 | 60 of 60 | CPU from the first picture |

With 6.0.0, 8-bit AV1 matches in 60 of 60 (the 8-bit copy, untouched by the change), `RKVA_RGA_P010=0` in 60 of 60, and
the widths that are not a multiple of 4 in 60 of 60 on the CPU with no kernel log line. With 5.5.0's rule for the RGA
lane, 1998x1080 and 2558x1440 took the RGA: the output was right, but the kernel logged `yuv10bit err win0 wstride is not
align` for every picture, and so did 10-bit VP9 at 854x480. AV1 at 854x480, 426x240 and 1366x768 never reached the
RGA (MPP's AV1 stride for them is not 64-aligned), and MPP hands 854x480 HEVC over 864 wide, a multiple of 4: it stays
on the RGA, right and without a log line.

With librga 1.10.3, 5.5.0's RGA blit reports success on every picture and writes packed NV15: frame 10 of the 1440p AV1
clip, read as P010 (`frame10-550-librga-1.10.3.png`), is the picture of issue #4, green and purple in the left five
eighths (62.5 %) of the frame and flat green to the right. 6.0.0 logs on its first picture

    rga: the RGA wrote packed 10-bit, not P010 (librga or kernel without the 10-bit mode, airockchip/librga#45): 10-bit pictures take the CPU repack

and the same frame is the test pattern (`frame10-600-librga-1.10.3.png`, byte-identical from both builds). With the
image's librga 6.0.0 logs `rga: NV15->P010 checked against the CPU repack: the RGA writes P010` and every picture of
that geometry stays on the RGA lane.

## By eye: mpv in the desktop session

At 01:57–01:58 UTC the maintainer watched three mpv windows on the board's screen (mpv 0.42.0-1~pd6 with the image's
settings: `hwdec=vaapi`, KDE profile applied, per mpv's log), the 1440p 10-bit AV1 clip looped six times each, with
6.0.0's first build:

| Window | Driver, librga | Driver log | Seen |
| --- | --- | --- | --- |
| 1 | 5.5.0, Rockchip's 1.10.3 | RGA lane, 360 of 360 pictures | the picture of issue #4: green and purple, squeezed to the left |
| 2 | 6.0.0, Rockchip's 1.10.3 | check failed on the first picture; CPU repack, 360 of 360 | the test pattern, correct |
| 3 | 6.0.0, the image's | check passed; RGA lane, 360 of 360 | the test pattern, correct |

At 02:42–02:43 UTC the maintainer watched the same three windows again with the release's own binary (.so `5cd8fff1…`)
and saw the same: window 1 the picture of issue #4, windows 2 and 3 the test pattern. Driver logs: 360 pictures on the
RGA (window 1); the check failed and 360 on the CPU (window 2); the check passed and 359 on the RGA (window 3, where mpv
ended one picture earlier).

Not run here: players other than FFmpeg and mpv, and a client that imports its own buffers.
