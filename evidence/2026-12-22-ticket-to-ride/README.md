# 2026-12-22: 7.0.0 "Ticket to Ride" on the board (KI-29 to KI-33)

Board: Orange Pi 5 Plus, a Plaid Pi Plus 8.5 test image (8.5 with one more Ethernet fix in its kernel; kernel
6.1.191-vendor-rk35xx, MPP 1.5.0 +pd36, librga2 2.2.0+git20260725.26a50ef, libva 2.23.0, FFmpeg 8.0.1, mpv 0.42.0,
Firefox 162.0.1, Mesa's Panthor driver for the GPU, `vgem` loaded). Runs on 2026-12-22 (UTC), in one boot; the FFmpeg
and Fluster runs headless, the players on the board's 4K screen. Nobody watched the pictures: every result here is a
comparison or a count.

Drivers: 6.0.0's `rockchip_drv_video.so` from its release package (sha256 `5cd8fff1…`) and the one from
`rockchip-vaapi_7.0.0-1_arm64.deb` (sha256 `c6f512c0…`), both loaded without installing (`LIBVA_DRIVERS_PATH`). Every
7.0.0 number in `results.txt` is from that driver file. Three earlier builds of 7.0.0's code went through most of the
same runs before the last fixes went in; their numbers are left out except where a line names them. 6.0.0 was run again
next to 7.0.0 for most sections; where its numbers are from earlier in the session, the section says so.

Clips (not included):
- 4K60 clips of real video, 30 to 90 s long: AV1 8-bit (a light and a heavy stretch), AV1 10-bit HDR10 and VP9
  Profile 2 HDR10; HEVC Main 10 at 1080p and 1440p (libx265 encodes of the HDR clip) and HEVC 8-bit at 2160p
  (libx265, FFmpeg's `testsrc2` pattern);
- odd sizes and short strides, 30 frames each: VP9 at 1919x1079 in 8-bit and 10-bit and VP9 Profile 2 at 1434x806
  (libvpx-vp9), AV1 at 1919x1079 in 8-bit and 10-bit (libaom) and AV1 10-bit at 858x480 (SVT-AV1), with 1920x1080 and
  854x480 clips as even controls;
- order hints (KI-30), 60 frames of `testsrc2`, once as written and once without `-aom-params`:

      ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 60 -pix_fmt yuv420p -c:v libaom-av1 -cpu-used 8 \
          -b:v 4M -g 30 -aom-params enable-order-hint=0 av1aom-nohint-8-1920x1080.mp4

- tile groups (KI-32), 8 frames of `testsrc2`: 128 tiles in 128 tile groups; with `-threads 1 -row-mt 0` added and
  `num-tile-groups=100` libaom wrote 64 groups:

      ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 8 -pix_fmt yuv420p -c:v libaom-av1 -cpu-used 8 \
          -b:v 6M -tile-columns 4 -tile-rows 3 -aom-params num-tile-groups=128 av1-tg128-1920x1080.mp4

- the short clips of sections 1 and 5, 150 frames of `testsrc2` at 1920x1080: H.264 (libx264, 3 B-frames), HEVC
  (libx265), VP9 (libvpx-vp9, one of them with alternate reference frames) and AV1 (SVT-AV1);
- VP8 (KI-33), 30 frames of `testsrc2` from libvpx at 640x480, 1280x720 (`-deadline realtime`), 1920x1080 and
  1919x1079, and the clip with hidden frames that `tests/va-kept-handles.sh` makes.

Method:
- frame by frame: every frame of the hardware decode as an md5 (`-f framemd5`), against FFmpeg's software decoder
  (libdav1d for AV1) or against the other driver;
- sample by sample (section 2): one frame of the hardware decode, downloaded in its own NV12 or P010, against the
  software decoder's own planar output, with no pixel-format conversion on either side (swscale changes the reference
  at odd widths);
- Fluster (github.com/fluendo/fluster) with its FFmpeg VA-API decoders for AV1, H.265, H.264 and VP9, one job at a
  time. A Fluster "Success" does not prove the hardware decoded, since FFmpeg falls back to software without saying
  so; the decoders' interrupt counts before and after each suite are given for that;
- the repository's own tests, built on the board from this release's tree;
- the players: mpv with the image's defaults and Firefox, full screen, the drop counts as each player reports them;
- `tests/fuzz/fuzz.sh 300` on a PC (x86-64, clang 21.1.8).

Not on the board: the checks of the fixes for more than 64 slice-data buffers, for short parameter buffers, for the
sizes of derived images and for the wait on a destroyed decoder's surfaces were made on a PC, with the driver built
against a stub in MPP's place. Their programs and output are not in this folder.

Output: `results.txt`.
