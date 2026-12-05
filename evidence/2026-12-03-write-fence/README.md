# 2026-12-03: the write fence against the AV1 band flicker (KI-16)

Board: Orange Pi 5 Plus, Plaid Pi Plus 7.5 (kernel 6.1.191-vendor-rk35xx, Mesa Panthor, MPP +pd35), HDMI output at
3840x2160@120, Chrome 158 in kiosk mode with the GPU sandbox on. Driver: the `v8-vgem-fence` branch (first build,
commit 3bd6e56; the second and third builds below add the fixes found on it). All times are UTC. `vgem.ko` built from the image's kernel source and
loaded before Chrome started (render node found by driver name). The test builds carried the working number 4.6.0
(4.6.0-rc1, 4.6.0-rc2); the release is 5.0.0, the code of 4.6.0-rc2.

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
  whose buffer the client holds. Correction (2026-12-04 07:22): these were not most of the 43. Matching each flash
  to the copies that ended 60 ms before to 25 ms after it, 34 of the 43 had a busy picture's unfenced copy near, 8 only
  a never-fenced surface's copy, 1 only fenced copies; across runs the never-fenced surface count varied (1 to 3) and
  the flash count did not follow it.
- One 10 s stall: an unfenced copy waited (DMA_BUF_IOCTL_SYNC START) for a GPU job that was itself waiting on one of our
  fences on another buffer, which only the same output thread signals, after that copy; vgem's 10 s expiry broke it. The
  release build bounds that wait (40 ms) and releases the decoder's pending fences past it. In S1 the same stall
  struck twice (five fences reached vgem's expiry: "signal ... failed: Connection timed out", and one was released by
  the watchdog 9.9 s after its attach, because the watchdog runs on the output thread, the thread that was blocked).

First-build soak, S1-S6 (2026-12-04 06:35-07:22, 2290-2655 each, a fresh Chrome per run): flashes 49, 43,
42, 66, 42, 44; dropped 2.5-3.4 %; nine 10 s freezes in 37 minutes of video, every one an unfenced copy of a busy
picture (bug B); 0 failed; kernel memory flat (SUnreclaim 125.2-125.7 MB).

## Second build (commit d746e25; 4.6.0-rc1 is c62f028, the same code with the fence on by default), 2026-12-04 07:22-08:26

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

## Third build (commit 90900c1, 4.6.0-rc2, the code of 5.0.0), 2026-12-05 08:24-09:43

vgem refuses a WRITE fence while GPU jobs still read the buffer (the busy pictures above). This build then fences the
buffer through the dma-buf sync-file interface: snapshot the readers (EXPORT_SYNC_FILE), attach the vgem fence as a
READ fence (vgem checks only for pending WRITE fences then), export everything and import it back as WRITE fences
(IMPORT_SYNC_FILE). Later GPU reads wait for the copy; the copy waits for the snapshot only. Driver log: the busy line
ends "fenced through a sync file" instead of "unfenced", the copy line carries `readers_us=` (its wait for the
snapshot) and still ends in ` fenced`; the summary line adds the count and how many of those waits hit the 40 ms bound.

Kernel side first, no display: `sffence.c` (this folder) runs the same ioctl sequence with a vgem READ fence standing
in for the GPU reader and checks each step: a direct WRITE attach is refused, the READ attach is accepted, a reader
added after the import waits for our fence, the snapshot signals when the old reader ends while the new reader still
waits, the buffer is idle once both are signalled, and the next direct attach is accepted. On this board (kernel
6.1.191-vendor-rk35xx): PASS 17/17 on a Panthor buffer (`BO_CREATE`, like Chrome's imported buffers) and on a
rockchip-drm dumb buffer (like the placeholders). The sequence costs the decoder 24.8 µs per busy picture on the
Panthor buffer (41.1 µs at most in 200 rounds), 7.3 µs (9.0 µs) on the dumb buffer.

Board runs: same board, page, recorder and judge as the second build; position 2290-2655; a fresh Chrome per run;
driver sha256 5724243f... with `RKVA_FENCE` unset, except B4 (`off`). Q7 starts in AV1 (`nolead=1`). P1-P3 ran after
Plaid Pi's MPP `+pd36` was installed: the +pd35 build plus a parser fix that removes most of the heavy-scene drops
(MPP stepped over the tile data one byte per call before each AV1 job) and three upstream AV1 fixes; not published on
2026-12-05. P3 with the display at 3840x2160@60. Readers = the copy's wait for the snapshot, p50 / p90 / max. Dropped
= Chrome's counter over the AV1 stretch (about 22,210 frames); longest stall from the media clock.

| Run | MPP | Fence | Flashes | Busy, fenced through a sync file | Busy, unfenced | Readers (µs) | Dropped | Longest stall |
|---|---|---|---|---|---|---|---|---|
| B4 | +pd35 | off | 267 | | | | 594 (2.7 %) | 0.50 s |
| Q1 | +pd35 | default | 0 | 162 | 0 | 7 / 11 / 3,357 | 617 (2.8 %) | 0.50 s |
| Q2 | +pd35 | default | 0 | 173 | 0 | 7 / 11 / 27 | 572 (2.6 %) | 0.50 s |
| Q3 | +pd35 | default | 0 | 158 | 0 | 6 / 11 / 15 | 583 (2.6 %) | 0.50 s |
| Q4 | +pd35 | default | 1 | 165 | 0 | 6 / 10 / 4,536 | 601 (2.7 %) | 0.50 s |
| Q5 | +pd35 | default | 1 | 171 | 0 | 6 / 11 / 36 | 602 (2.7 %) | 0.50 s |
| Q6 | +pd35 | default | 0 | 161 | 0 | 6 / 11 / 7,683 | 574 (2.6 %) | 0.25 s |
| Q7 | +pd35 | default, no lead-in | 0 | 162 | 0 | 7 / 11 / 15 | 571 (2.6 %) | 0.25 s |
| P1 | +pd36 | default | 2 | 98 | 0 | 7 / 10 / 15 | 210 (0.9 %) | 0.00 s |
| P2 | +pd36 | default | 0 | 89 | 0 | 7 / 11 / 13 | 196 (0.9 %) | 0.00 s |
| P3 | +pd36, 60 Hz | default | 0 | 28 | 0 | 6 / 10 / 15 | 181 (0.8 %) | 0.00 s |

- The path works as designed: all 1,152 busy pictures of Q1-Q7 were fenced through a sync file, none unfenced, no
  sync-file error. Chrome's GPU reads carry READ fences, which the READ attach needs.
- The copy waited 6-7 µs for the snapshot's readers in the typical case: the old reader had nearly always finished.
  Three waits were long (3.4, 4.5 and 7.7 ms); none reached the 40 ms bound. No reader wait broken, no cycle break,
  no copy over 100 ms.
- Per fenced run: 22,800 fences attached, 0 failed, 0 released late, 0 fence signal errors. Kernel memory flat
  between runs (SUnreclaim 128.8-129.5 MB over the eleven runs); no new AV1 decoder timeouts.
- No frame cost: 2.6-2.8 % dropped with the fence, 2.7 % without; the media played at 0.992-0.994 of real time either
  way.
- The four flashes left (Q4, Q5, two in P1) had only fenced copies near (60 ms before to 25 ms after). Each band
  differed from the previous frame by 0.9-6.7 and matched the picture one flip further back; B4's flashes differed by a
  median of 16.7 (smallest 6.5) and matched pictures 1 to 14+ flips back. Most likely a repeated or late frame that the
  3x test catches, not an unfinished copy. Not checked by eye.
- All A-B-A patterns (stale or not, the recorder's raw count): 884 in B4, 461-498 in Q1-Q7, 250-260 in P1-P3, where
  fewer dropped frames mean fewer repeats.
- With +pd36 (an MPP build that is not published yet) the busy pictures fall from about 165 a run to 89-98 at 120 Hz and 28 at 60 Hz (the decoder keeps further
  ahead), drops fall to 0.8-0.9 % (none in the eagle) and the media keeps 0.998-0.999 of real time.
- By eye, 2026-12-05 11:42-11:49, at the board, on the rc2 binary: a desktop launcher with the measured Chrome command line, a throwaway profile,
  the whole 2290-2655 cut, sound on, +pd36, 120 Hz, no recorder. Verdict: no flicker in either scene ("no flicker
  with fix on", given during the eagle; asked later about the snow: "the snow looked clean too"). That viewing's
  numbers: 214 of 22,041 frames dropped (1.0 %; eagle 0, snow 212), no stall, 22,800 fences attached, 88 busy
  pictures all fenced through a sync file (readers p50 7 µs, max 1.4 ms), 0 failed, late, broken or cut short. The
  fence counts here and above come from the driver's summary line, written every 600 pictures, so the last pictures of
  each decoder are not in them.
- Not tested: VP9 on the import path, which the fence does not cover (720 copies a run in the 20 s VP9 lead-in, on 23
  surfaces, no flash near any of them); film grain streams; Chromium; streams other than itag 401; 1080p; a boot
  without vgem. Nobody watched the screen during the recorder runs; their counts come from the recorder.

## Release code (4.6.0-rc2 plus three rounds of review fixes), 2026-12-05 18:19-19:32

Four reviewers, then two more rounds of two, went over the release; their code findings were fixed, one commit each
(`git log 90900c1..` lists them): the vgem fd rotation forgets the old fd's handles under `out_lock` and opens the new
fd first; the watchdog runs under `out_lock`, for AV1 decoders only, every 100 ms; the fence and its copy rules are
decided once per decoder (AV1, output thread running, vgem present); a refused packet releases its fence at once; a vgem
import is retried after ENOMEM or EINTR, three times in a row at most; a GEM handle another surface holds is not closed;
an outdated picture is dropped before its copy; a picture whose surface is gone is dropped instead of being written into
another surface (every codec); imports are recognised as dma-bufs by `fstatfs`; RGA copies into plain surfaces keep
their in-fence. Same board, page and recorder, MPP `+pd36` (not published yet), 3840x2160@120, a fresh Chrome per run:

| Build | Runs | Stale flashes | Dropped | Eagle | Busy pictures fenced through a sync file / unfenced |
|---|---|---|---|---|---|
| first round's fixes (c8253d6) | F1-F3 | 1, 1, 0 | 0.9-1.0 % | 0 | 100-108 / 0 |
| second round's (88f77f6) | G1-G3 | 1, 1, 1 | 0.8-1.0 % | 0 | 103-110 / 0 |
| release code (f01da00; later commits change comments only) | H1-H3 | 0, 0, 0 | 0.8-1.0 % | 0 | 93-98 / 0 |

In every run: 0 failed, late, broken or cut short, 0 sync-file errors, 0 copies over 100 ms, the vgem fd re-opened once,
no new AV1 task timeouts. Before the G and H series the same build decoded H.264 8-bit, HEVC Main 10 and VP9 profile 2
test clips and six 4K AV1 clips (8- and 10-bit, 1 to 64 tiles) through FFmpeg frame-identical to 4.5.0 (framemd5,
120-241 frames each), and mpv played 10-bit HEVC through the RGA lane (480 RGA copies, no errors; drops not measured).
