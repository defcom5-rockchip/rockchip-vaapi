# 2026-12-22 and 12-23: 7.5.0 "Ticket to Ride" on the board (KI-34, the copy that did not wait for the compositor)

Board: Orange Pi 5 Plus, a Plaid Pi Plus 9.0 test image (kernel 6.1.191-vendor-rk35xx with `vgem` loaded, MPP 1.5.0
`+pd36`, librga2 2.2.0+git20260725.26a50ef, libva 2.23.0, FFmpeg 8.0.1, mpv 0.42.0-1~pd6, Firefox 162.0.1, KDE
Plasma 6.6.7 on Wayland, Mesa 26.2.4 with its Panthor driver, a 3840x2160 screen at 120 Hz). All runs in one boot,
2026-12-22 and 12-23 (UTC). The FFmpeg, gate and Fluster runs are headless; mpv plays full screen in the desktop
session.

Drivers, loaded without installing (`LIBVA_DRIVERS_PATH`): 7.0.0's `rockchip_drv_video.so` from its release package
(sha256 `c6f512c0…`), 7.5.0's from `rockchip-vaapi_7.5.0-1_arm64.deb` (sha256 `dee7215b…`), and on 12-22 the builds
of the fix while it was reviewed, the last of them (`c4aec75f…`, commit 76aec8f) the same source as 7.5.0 apart from
the version string. Every 7.5.0 number in `results.txt` is from 7.5.0's file; lines from the fix's builds or from
12-22 say so.

The meter (`tools/`):
- `gen_tearclip.py` writes a 4K60 clip whose frame number is drawn as a bar code in nine places (a 3 x 3 grid) on a
  background that moves everywhere; `encode-clips.sh` holds the commands the five clips were encoded with (20 s each:
  VP9 Profile 2 HDR10, VP9 Profile 0, H.264, HEVC Main 10 HDR10 and AV1 10-bit HDR10, all 3840x2160 at 60 fps);
- `tearread.py` (as root) finds the plane that shows a 3840x2160 buffer, maps that buffer through a PRIME handle
  about 185 times a second and reads the nine numbers. A sample is thrown away when the display moved to another
  buffer during the read or the GPU was still drawing into it; a sample whose nine numbers differ is *mixed*: one
  picture made of two;
- `tearrun.sh` plays a clip with mpv in the desktop session (the environment taken from plasmashell), reads the screen
  for the given time and asks mpv for its drop counters over its IPC socket. It assumes the image's desktop user and
  mpv profile; change those two names for another system.

Other runs:
- every frame of a hardware decode as an md5 (`ffmpeg -hwaccel vaapi`, `-f framemd5`), 7.5.0 against 7.0.0, on
  19 clips made on the board with FFmpeg's `testsrc2` pattern after the list in
  `evidence/2026-12-22-ticket-to-ride/README.md` (odd sizes and short strides with their even controls, order hints,
  128 tile groups, VP8, and 150-frame H.264, HEVC and VP9 clips); new encodes, with the commands that file gives where
  it gives them. 7.0.0's 4K clips of real video were not in this compare;
- the 1434x806 VP9 Profile 2 clip ten times through `ffmpeg` with each driver (KI-29's crash);
- the gate of 7.0.0's release (the repository's own tests, built on the board from the release tree, and the
  reviewers' board checks: polling `vaSyncSurface` against the software decoder, running out of descriptors);
- Fluster (github.com/fluendo/fluster, commit 4deabd8) with its FFmpeg VA-API decoders for AV1, H.265, H.264 and VP9,
  one job at a time, 7.0.0 and 7.5.0 back to back. A Fluster "Success" does not prove the hardware decoded, since
  FFmpeg falls back to software without saying so; the decoders' interrupt counts before and after each suite are
  given for that.

Watched: the maintainer looked at the fix's build on 2026-12-23 (see `KNOWN-ISSUES.md`, KI-34).

Not run: the fuzz targets (they build the header code, which 7.5.0 does not change), the browsers on 7.5.0's own file
(section 4 of `results.txt` is from the fix's builds), GNOME, Arm's Mali driver, GStreamer and the Orange Pi 5B.
`encode-clips.sh` was put together from the commands the clips were made with and has not been run again as one script.

Output: `results.txt`.
