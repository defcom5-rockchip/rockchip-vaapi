# 2026-12-03: the write fence against the AV1 band flicker (KI-16)

Board: Orange Pi 5 Plus, Plaid Pi Plus 7.5 (kernel 6.1.191-vendor-rk35xx, Mesa Panthor, MPP +pd35), HDMI output at
3840x2160@120, Chrome 158 in kiosk mode with the GPU sandbox on. Driver: the `v8-vgem-fence` branch (first build,
commit 3bd6e56; the release build adds the fixes listed at the end). `vgem.ko` built from the image's kernel source and
loaded before Chrome started (render node found by driver name).

Content: YouTube's own 4K60 AV1 stream (itag 401, 8-bit, level 5.1, 4x1 tiles, no film grain) fed through a Media Source
page that reproduces YouTube's VP9-to-AV1 switch and carries the stream's Opus audio, so the browser's clock keeps real
time and late pictures are shown late (without an audio track Chromium pauses its clock instead, and the race has little
chance to show). Positions 38:45-42:55 of the test video: the eagle (38:50-39:20) and the snow (42:10-42:50), the two
scenes in which 4.5.0 flickers by eye.

Judge: a scanout recorder (root) reading the composited screen's buffer at every page flip, with the same stale-band
test as the 2026-12-02 measurement in KNOWN-ISSUES KI-16.

| | B2: fence off (RKVA_FENCE unset) | F1: fence on (RKVA_FENCE=vgem) | S1: fence on, soak run 1 |
|---|---|---|---|
| positions | 38:45-42:55 | 38:45-42:55 | 38:10-44:15 (365 s) |
| stale-band flashes, whole run | 267 | 43 | 49 |
| eagle / snow | 75 / 175 | 11 / 30 | - |
| frames dropped, AV1 part | 596 of 15,186 (3.9 %) | 592 of 15,182 (3.9 %) | 662 of 22,209 (3.0 %) |
| longest stall | 0.50 s | 10.50 s (one, the deadlock below) | 10.50 s (two episodes) |
| fences | - | 14,235 attached, 165 busy (1.1 %), 0 failed, 2 released by the watchdog | 19,675 attached, 125 busy (0.6 %), 0 failed, 6 by the watchdog, 5 expired |

Findings on the first build, fixed in the release build:
- Two of the 25 surfaces were placeholders the browser exported before decoding (not imported buffers); the first build
  fenced imported surfaces only, so 1,190 of 15,795 pictures were copied unfenced, and 39 of the 43 remaining flashes
  had such a copy ending in the 60 ms before them. The release build fences every surface whose buffer the client holds.
- One 10 s stall: an unfenced copy waited (DMA_BUF_IOCTL_SYNC START) for a GPU job that was itself waiting on one of our
  fences on another buffer, which only the same output thread signals, after that copy; vgem's 10 s expiry broke it. The
  release build bounds that wait (40 ms) and releases the decoder's pending fences past it. In S1 the same stall
  struck twice (five fences reached vgem's expiry: "signal ... failed: Connection timed out", and one was released by
  the watchdog 9.9 s after its attach, because the watchdog runs on the output thread, the thread that was blocked).

The release build's re-run and soak are recorded here when done.
