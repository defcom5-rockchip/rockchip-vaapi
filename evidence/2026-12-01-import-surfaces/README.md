# Imported surfaces (KI-23) on an Orange Pi 5 Plus — 2026-11-30 and 2026-12-01

Orange Pi 5 Plus (RK3588) running the Plaid Pi Plus 7.0 image: KDE Plasma on Wayland, Mesa Panthor, MPP `+pd35`, kernel
6.1.191. The runs were scripted and driven over SSH by Claude (see "AI-assisted development" in the README); the
scripts count what the driver logged (`RK_VAAPI_LOG`), which decoder cores were busy, and the number of
24,883,200-byte dma-bufs in `/sys/kernel/debug/dma_buf/bufinfo` (the driver's 3840×2160 surfaces: about 26 while a 4K
video plays, 49-50 in the frozen state of KI-23). Times in the logs are seconds from the earliest time in each file
(`t+Ns`); the board's own folder (`<board-dir>`), screenshot names and test-clip file names are placeholders.

The code was tested as it stood on a work branch; the commits named here are the ones on `main` with the same code and
tests: `9da27e5` (tested 2026-11-30) and `2924878` (the 4.5.0 code; 4.5.0 adds only the changelog and the
version string). Builds from the branch still called themselves 4.0.0 in `vainfo`.

Test video for the codec switch: https://www.youtube.com/watch?v=enYt0JR6kwo (a 4K title YouTube started in VP9 and
moved to AV1 about 20 seconds in, in some runs and not others; to these browsers it sent both codecs as 8-bit).

| file | driver | run | result |
|---|---|---|---|
| `va-tests-9da27e5.txt` | `9da27e5` built on the board | `tests/va-import-surfaces.sh`, the full run | passes |
| `va-tests-9da27e5-and-4.0.0.txt` | the same build up to the refusal list, then the installed 4.0.0 | `tests/va-import-surfaces.sh`, same clips and buffers | 4.0.0 fails ("7 still show the FIRST clip", unsupported layouts accepted) |
| `chromium-switches-9da27e5.txt` | `9da27e5` through `LIBVA_DRIVERS_PATH` | Chromium 156 with `--disable-gpu-sandbox`, five VP9 to AV1 switches | 150 imports, 0 refused, AV1 start window 722-796 ms; the first six tries before playback began are in the log |
| `va-tests-2924878.txt` | `2924878` built on the board | `tests/va-import-surfaces.sh` on MPP: VP9 and VP8 8-bit, two VP9 profile 2 clips | 67 of 67 descriptor cases; 0 failures at 8 and 10 bits |
| `chromium-switch-2924878.txt` | same, through `LIBVA_DRIVERS_PATH` | Chromium 156, GPU sandbox on, VP9 to AV1 | 25 import requests, all honoured, at most 26 buffers, 0 driver errors |
| `chrome-switch-2924878.txt` | same; Chrome launched with this build, the video played again later in the same session (the launch line is not in this summary) | Chrome 158, GPU sandbox on, VP9 to AV1 at t+23s | 24 import requests, all honoured, at most 25 buffers, 0 driver errors |
| `chromium-switch-package.txt` | 4.5.0~rc1 package, installed (the 4.5.0 code) | Chromium 156, VP9 to AV1 | 24 import requests, all honoured, at most 26 buffers, 0 driver errors |
| `chrome-package-noswitch.txt` | same package | Chrome 158, four sessions | YouTube stayed on VP9 for 100 s each time: no switch to test; 0 driver errors |
| `firefox-mpv-package.txt` | same package | Firefox 161 (two local VP9 files: 8-bit and profile 2), mpv `hwdec=vaapi` (HEVC Main 10, VP9 profile 2, VP9 8-bit) | hardware decode in all five, 0 driver errors; Firefox's decoder use shows in the second pass (lines 8-13), the first pass sampled too early |
| `package-4.5.0-tests.txt` | 4.5.0-1, the released package (sha256 `c3825802…`), installed | `tests/va-import-surfaces.sh`; hardware against ffmpeg's software decoder (framemd5) on three 20-second clips | ALL PASS (120 checks); VP9 8-bit 511/511, VP9 profile 2 1200/1200, HEVC Main 10 654/654 frames bit-identical |
| `regression-4.5.0.txt` | 4.5.0-1 package, installed | `tests/va-export-before-decode.c`, `tests/multi-decode.sh` (10 rounds, three clips in one process), `tests/abandon-soak.sh` (10 minutes, under a screenless KWin) | all three pass: the export layouts as expected; 10 of 10 rounds bit-identical; 193 decoders in 10 minutes with dma-buf fds flat (max 51, limit 100). One decoder per play: with Mesa Panthor mpv keeps its first decoder, so the early-abandon path the test was written for was not exercised |

After each switch, five screenshots taken a few seconds apart showed the video advancing, checked by eye, in the
Chrome `2924878` run, the Chromium `2924878` run and the Chromium package run (the screenshots are frames of the YouTube
video and are not published here). With 4.0.0 on 2026-11-29, all five such switches in Chrome and Chromium froze on the
last VP9 pictures; in the four that were counted there were 49-50 buffers, and the five screenshots of one frozen run
showed the same scene. Those 4.0.0 runs were watched on the screen, three of them also counted by a monitoring script;
their logs are not in this folder.

2026-12-02, on the Plaid Pi Plus 7.5 release image with this package (no driver log, no files here): by eye, Chrome
158's picture kept moving through the VP9 to AV1 switch (watched by the maintainer); Firefox 161 played the test
video's 4K60 AV1 on the AV1 decoder (its interrupt rate was about 63 a second), smooth by eye. The flicker found the
same day in demanding AV1 scenes in Chrome and Chromium is KI-16 in KNOWN-ISSUES.md.

Not checked: a long run in a browser; a 10-bit stream switching codec in a browser; Firefox across the YouTube
switch; AV1 in `tests/va-import-surfaces` (its clips are VP9 and VP8).
