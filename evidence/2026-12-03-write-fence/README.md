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
  fenced imported surfaces only, so 1,190 of 15,795 pictures were copied unfenced. The second build fences every surface
  whose buffer the client holds. Correction (PC, 2026-12-04 00:22): these were not most of the 43. Matching each flash
  to the copies that ended 60 ms before to 25 ms after it, 34 of the 43 had a busy picture's unfenced copy near, 8 only
  a never-fenced surface's copy, 1 only fenced copies; across runs the never-fenced surface count varied (1 to 3) and
  the flash count did not follow it.
- One 10 s stall: an unfenced copy waited (DMA_BUF_IOCTL_SYNC START) for a GPU job that was itself waiting on one of our
  fences on another buffer, which only the same output thread signals, after that copy; vgem's 10 s expiry broke it. The
  release build bounds that wait (40 ms) and releases the decoder's pending fences past it. In S1 the same stall
  struck twice (five fences reached vgem's expiry: "signal ... failed: Connection timed out", and one was released by
  the watchdog 9.9 s after its attach, because the watchdog runs on the output thread, the thread that was blocked).

First-build soak, S1-S6 (2026-12-03 23:35 - 2026-12-04 00:22, 2290-2655 each, a fresh Chrome per run): flashes 49, 43,
42, 66, 42, 44; dropped 2.5-3.4 %; nine 10 s freezes in 37 minutes of video, every one an unfenced copy of a busy
picture (bug B); 0 failed; kernel memory flat (SUnreclaim 125.2-125.7 MB).

## Second build (commit d746e25, the code of 4.6.0-rc1), 2026-12-04 00:22-01:26

Same board, page, recorder and judge; position 2290-2655 (370 s of AV1); a fresh Chrome per run. B3 and T1-T6 run build
2 (sha256 1d29335c...); R1 and N1 run rc1 (sha256 e0541c86..., commit c62f028) with `RKVA_FENCE` unset, i.e. the
default; N1 starts in AV1 (`nolead=1`, no VP9 lead-in). "Near" = a copy ending 60 ms before to 25 ms after the flash.

| Run | Fence | Flashes | Near a busy copy | Only fenced copies near | Dropped | Longest stall | Busy | Reader waits broken |
|---|---|---|---|---|---|---|---|---|
| B3 | off | 250 | | | 3.0 % | 0.50 s | | |
| T1 | vgem | 34 | 31 | 3 | 2.7 % | 0.50 s | 158 (0.7 %) | 3 |
| T2 | vgem | 31 | 25 | 6 | 2.4 % | 0.50 s | 143 (0.6 %) | 6 |
| T3 | vgem | 26 | 25 | 1 | 2.5 % | 0.25 s | 147 (0.6 %) | 2 |
| T4 | vgem | 34 | 31 | 3 | 2.7 % | 0.50 s | 138 (0.6 %) | 5 |
| T5 | vgem | 37 | 34 | 3 | 2.9 % | 0.50 s | 154 (0.7 %) | 3 |
| T6 | vgem | 40 | 37 | 3 | 2.9 % | 0.50 s | 172 (0.8 %) | 4 |
| R1 | unset (rc1) | 21 | 18 | 3 | 2.5 % | 0.50 s | 147 (0.6 %) | not counted |
| N1 | unset (rc1), no lead-in | 35 | 35 | 0 | 2.8 % | 0.50 s | 169 (0.7 %) | 2 |

- No freeze in the eight fence runs (49 minutes of video): wall time 372.6-373.2 s for 370 s of media in every run.
- Bug B fixed: 23 reader waits broken in T1-T6, each after 40 ms; longest unfenced-busy copy 50.3-52.0 ms per run.
- Bug A fixed: every AV1 copy is `fenced` or `unfenced-busy`; in N1 Chromium created 26 placeholder surfaces and no
  imported ones, all fenced (22,631 attached, 169 busy).
- The default works: with nothing set, rc1's log opens with `fence: vgem at /dev/dri/renderD131`.
- 0 failed, 0 late, 0 fence signal failures, 0 copies over 100 ms in all runs; the vgem fd was re-opened once per run
  (after 20,004 fences) with nothing unusual after it.
- No frame cost: 2.4-2.9 % dropped with the fence, 3.0 % without. Kernel memory flat (SUnreclaim 124.2-124.4 MB),
  kernel log quiet since the vgem load.
- What remains is finding C, the busy pictures: 183 of the 202 flashes in T1-T6 had an unfenced-busy copy near, and in
  N1 (no lead-in copies to blur the count) 35 of 35, from 171 busy copies: about 1 in 5 busy pictures flashes. Of the
  19 "only fenced near" flashes in T1-T6, 7 of the 12 checked (T1, T2, T4) sit 19-23 ms before a broken reader wait
  (fences released to break it); the other 5, one or two a run, are unexplained.
- Not tested: film grain streams, Chromium, other streams than itag 401, 1080p, two videos at once, a Chrome process
  older than one run, a boot without vgem. Nobody watched the screen; the counts come from the recorder.

## Third build (4.6.0-rc2): busy pictures fenced through a sync file -- board runs pending

vgem refuses a WRITE fence while GPU jobs still read the buffer (the busy pictures above). rc2 then fences the buffer
through the dma-buf sync-file interface: snapshot the readers (EXPORT_SYNC_FILE), attach the vgem fence as a READ fence
(vgem checks only for pending WRITE fences then; PC's vgemfence step 13a, PASS on this board 2026-12-03), export
everything and import it back as WRITE fences (IMPORT_SYNC_FILE). Later GPU reads wait for the copy; the copy waits for
the snapshot only. Driver log: the busy line ends "fenced through a sync file" instead of "unfenced", the copy line
carries `readers_us=` (its wait for the snapshot) and still ends in ` fenced`; the summary line adds the count and how
many of those waits hit the 40 ms bound. `sffence` (handoff 2026-12-03, files/plaid-v8/) checks the kernel side of the
sequence with a vgem READ fence standing in for the GPU reader.
