# 2026-12-16: the release code of 5.5.0 on the board (KI-25 video processing, KI-26 earned zero-copy)

Board: Orange Pi 5 Plus, a Plaid Pi Plus 8.0 test image (8.0 with mpv 0.42.0-1~pd6 and one Ethernet fix in its kernel; kernel 6.1.191-vendor-rk35xx,
Mesa Panthor, MPP +pd36, KWin 6.6.7 as Ubuntu ships it, so every window is composited), HDMI output at 3840x2160@120,
HDR off. Driver: rel/5.5.0 at 6717e70 (the release's source; later commits change only documents, the package's
text and a comment in tests/va-vpp.sh), built for arm64 on another computer and loaded without installing it (`LIBVA_DRIVERS_PATH`); the installed
5.0.0 is the reference. Every run from 05:20 to 05:47 UTC. The C tests were built for arm64 on another computer and
run on the board with the scripts in `tests/`.

Versions, read from the board: Chrome Beta 160.0.8195.19 (Google's package, unpacked and run without installing it),
Chrome 159.0.8154.58, Firefox 162.0, mpv 0.42.0-1~pd6 (installed) and 0.42.0-1~pd4 (unpacked, for runs B2 and B0).

`vgem`: loaded in every run (the image loads the module at boot). In every run that decoded AV1 the driver's log says
the write fence found `vgem`; the runs without AV1 have no fence line, because the fence is for AV1 only.

## 1. The profile list for other clients

`vainfo` with 5.5.0 names the driver `5.5.0 Number Nine "Imagine 128" (defcom5)`; its profiles and entrypoints are line
for line those of the installed 5.0.0 (10 profiles). Video processing is offered to Chromium only (recognised by its
command line); Chrome's GPU process is the one that ran here.

## 2. `tests/va-vpp.sh` (va-vpp.txt)

Pixel checks 0 failures in 4178. With `RKVA_VPP=1` every stage passes except one line, "open file descriptors: 9 before,
10 after": the extra descriptor is MPP's log socket, opened on the first decoder and kept, so the test's count is
wrong, not the driver (the same line on 2026-12-07). Posing as Chromium's GPU process: offered, menu and one clear pass.
Any other client: not offered. `RKVA_VPP=0` with the GPU-process command line: not offered. Decoding into cleared
surfaces (`tests/va-import-surfaces.sh` with `RKVA_VPP=1`): all pass, every pooled surface cleared before decoding.
The driver's largest surface size is shown as `<max>`.

## 3. `tests/va-kept-handles.sh` (va-kept-handles.txt)

48 checks pass, 1 fails: "hidden reuse: vaSyncSurface failed" on the VP8 clip (a surface whose last decode was a hidden
VP8 frame). The same single failure as the third test build on 2026-12-14, and it fails on 5.0.0 as well: MPP gives
no output for a hidden VP8 frame. It is a separate, open item, not part of KI-26.

## 4. Chrome (two minutes each of 4K60, positions 38:10-40:10 of the test video, through a Media Source page)

| Run | Browser | Driver | Stream | Path | Decode | Clears (refused) | Dropped |
|---|---|---|---|---|---|---|---|
| B-EV | Chrome Beta 160.0.8195.19 | 5.5.0 | VP9 (itag 315) | export | hardware | 15 (0) | 5 of 7,507 |
| B-EA | Chrome Beta 160.0.8195.19 | 5.5.0 | AV1 (itag 401) | export | hardware | 26 (0) | 3 of 7,515 |
| B-IV | Chrome Beta 160.0.8195.19 | 5.5.0 | AV1 lead-in, then VP9 | import | hardware | 48 (0) | 3 of 7,493 |
| S-A1 | Chrome 159.0.8154.58 | 5.5.0 | AV1 | export | hardware | none (159 does not ask) | 0 of 7,514 |
| R-A1 | Chrome 159.0.8154.58 | 5.0.0 | AV1 | export | hardware | none | 0 of 7,516 |

Hardware decode means Chrome's GPU process had the driver and MPP mapped and held the decoder. Chrome logged no "Failed
to clear VASurface with VPP" in any run, which says little (Chrome 160 did not print it with 5.0.0 either, KI-25); the
driver wrote no picture "anyway" and refused no clear. Clear times (4K NV12, from the driver's log), median and
longest: B-EV 3.2 and 5.6 ms, B-EA 7.9 and 14.7 ms, B-IV 3.5 and 18.2 ms. The stale-band check on a scan of every
composited frame found no band matching an older frame in any run. Chrome takes no zero-copy with 5.5.0 (it exports
each surface once, then reads it again without exporting): every picture was copied, one evidence line per decoder,
as 5.0.0 copied every picture in R-A1.

## 5. Picture order through `--vo=dmabuf-wayland` (barcode.txt)

A 4K60 HEVC clip with each picture's number in a barcode, full screen; four aspect changes over mpv's IPC at 5 s (each
one rebuilds mpv's output); then 6 s of the composited screen, read 152 to 162 times a second (the display runs at
120 Hz).

| Run | Driver | mpv | Steps backward | Zero-copy |
|---|---|---|---|---|
| B1 | 5.5.0 | 0.42.0-1~pd6 (exports and syncs each picture it shows), dmabuf-wayland | 0 | on: 824 pictures held |
| B2 | 5.5.0 | 0.42.0-1~pd4 (its dmabuf-wayland output as released), dmabuf-wayland | 0 | never on: 899 copied |
| B3 | 5.5.0 | 0.42.0-1~pd6, gpu-next | 0 | on: 813 held |
| B0 | 5.0.0 | 0.42.0-1~pd4, dmabuf-wayland | 158 (and 25 torn reads) | on twice: 81 held, 818 copied |

B0 is the fault of KI-26 on this board, composited; B2 is the same client with 5.5.0.

## 6. Firefox 162 (the same page, about 35 s of 4K60 from position 38:05)

| Run | Driver | Stream | Decode | Zero-copy | Dropped |
|---|---|---|---|---|---|
| FXA55 | 5.5.0 | AV1 | hardware | on once 50 pictures had been taken (credit 50 of 50, 18 surfaces); 2,109 held, 92 copied (all before it came on), never off | 97 of 2,110 |
| FXA50 | 5.0.0 | AV1 | hardware | on at the start (5.0.0's rule) | 89 of 2,112 |
| FXV55 | 5.5.0 | VP9 | hardware | on once 50 pictures had been taken; 2,064 held, 50 copied, never off | 92 of 2,103 |

No image reads, no decoder timeouts or errors in the driver's log. 5.5.0 copies each decoder's pictures until the
client has earned zero-copy: a picture counts once the client has taken it, after its decode, so the AV1 decoder had
decoded and copied 92 pictures by the time the 50th was taken (why 42 more than with VP9 was not examined). 97 against
89 dropped is one pair of runs; the difference was not examined further. VP9 was not run with 5.0.0.

## 7. The package's own driver binary (07:16 to 07:27 UTC)

The `rockchip_drv_video.so` of the release package `rockchip-vaapi_5.5.0-1_arm64.deb`, unpacked and loaded the same way
(not installed). `vainfo`: the same output as in section 1. `tests/va-vpp.sh`: as in section 2 (pixel checks 0
failures in 4178, the one known descriptor line). `tests/va-kept-handles.sh`: 48 pass and the KI-27 failure, as in
section 3. Picture order through `--vo=dmabuf-wayland`: 0 steps backward with mpv 0.42.0-1~pd6 (zero-copy on, 819
pictures held) and with 0.42.0-1~pd4 (never on, 898 copied). Chrome Beta 160.0.8195.19, AV1 on the export path for two
minutes: hardware decode, 26 clears (none refused), 2.1 ms at the median and 12.4 ms the longest, 11 of 7,513 frames
dropped, no band matching an older frame. Firefox 162, AV1 for about 35 s: hardware decode, zero-copy on and never off,
94 of 2,110 dropped.

## Not covered here

Chromium 160 itself; AV1 on Chrome's import path (it ran with the test build of 2026-12-07, KI-25); H.264 and HEVC in
Chrome 160; 10-bit in Chrome 160 (one 10-bit VP9 run, export path, with that test build); `--in-process-gpu` and the
out-of-process video decoder; the Orange Pi 5B and Arm's Mali driver; Firefox's H.264 path with this build (it ran
with the third test build of KI-26, 2026-12-14); long runs.
