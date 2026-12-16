# 2026-12-16: the release code of 5.5.0 on the board (KI-25 video processing, KI-26 earned zero-copy)

Board: Orange Pi 5 Plus, a Plaid Pi Plus 8.0 test image (8.0 with mpv 0.42.0-1~pd6; kernel 6.1.191-vendor-rk35xx,
Mesa Panthor, MPP +pd36, KWin 6.6.7 as Ubuntu ships it, so every window is composited), HDMI output at 3840x2160@120,
HDR off. Driver: rel/5.5.0 at 6a9e048 (the code of the release; later commits change only documents), built for arm64
and loaded without installing it (`LIBVA_DRIVERS_PATH`); the installed 5.0.0 is the reference. Every run from 05:20 to
05:47 UTC. The C tests were built for arm64 on another computer and run on the board with the scripts in `tests/`.

## 1. The profile list for other clients

`vainfo` with 5.5.0 names the driver `5.5.0 Number Nine "Imagine 128" (defcom5)`; its profiles and entrypoints are line
for line those of the installed 5.0.0 (10 profiles). Video processing is offered to Chromium's GPU process only.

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
to clear VASurface with VPP" in any run; the driver wrote no picture "anyway" and refused no clear. Clear times on the
AV1 run: median 8.6 ms, longest 14.7 ms (4K NV12; the browser's clears run on whatever core its thread is on, see
KI-25). The stale-band check on a scan of every composited frame found no band matching an older frame in any run. Chrome takes no
zero-copy with 5.5.0 (it exports each surface once, then reads it again without exporting): every picture was copied,
one evidence line per decoder, as 5.0.0 copied every picture in R-A1.

## 5. Picture order through `--vo=dmabuf-wayland` (barcode.txt)

A 4K60 HEVC clip with each picture's number in a barcode, full screen; four aspect changes over mpv's IPC at 5 s (each
one rebuilds mpv's output); then 6 s of the composited screen read at every page flip.

| Run | Driver | mpv | Steps backward | Zero-copy |
|---|---|---|---|---|
| B1 | 5.5.0 | 0.42.0-1~pd6 (exports and syncs each picture it shows), dmabuf-wayland | 0 | on: 824 pictures held |
| B2 | 5.5.0 | 0.42.0-1~pd4 (as released), dmabuf-wayland | 0 | never on: 899 copied |
| B3 | 5.5.0 | 0.42.0-1~pd6, gpu-next | 0 | on: 813 held |
| B0 | 5.0.0 | 0.42.0-1~pd4, dmabuf-wayland | 158 (and 25 torn reads) | on |

B0 is the fault of KI-26 on this board, composited; B2 is the same client with 5.5.0.

## 6. Firefox 162 (the same page, about 35 s of 4K60 from position 38:05)

| Run | Driver | Stream | Decode | Zero-copy | Dropped |
|---|---|---|---|---|---|
| FXA55 | 5.5.0 | AV1 | hardware | on after 50 pictures (credit 50 of 50, 18 surfaces); 2,109 held, 92 copied, never off | 97 of 2,110 |
| FXA50 | 5.0.0 | AV1 | hardware | on at the start (5.0.0's rule) | 89 of 2,112 |
| FXV55 | 5.5.0 | VP9 | hardware | on after 50 pictures; 2,064 held, never off | 92 of 2,103 |

No image reads, no decoder timeouts or errors in the driver's log. 5.5.0 copies each decoder's first pictures until
the client has earned zero-copy. 97 against 89 dropped is one pair of runs; the difference was not examined further.

## Not covered here

Chromium 160 itself; 10-bit AV1 and 10-bit on the import path in Chrome 160; the Orange Pi 5B and Arm's Mali driver;
Firefox's H.264 path with this build (it ran with the 2026-12-13 test build); long runs.
