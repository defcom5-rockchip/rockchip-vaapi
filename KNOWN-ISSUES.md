# Known Issues

Hardware-verified on Orange Pi 5B (RK3588S) unless noted. Reports from other
RK3588/RK3588S boards are welcome — decode silicon is identical across the two,
so behaviour should match.

Current as of **v7.5.0** (2026-12-23).

---

## KI-1: H.264 B-frame corruption — ROOT CAUSE FOUND, fixed in v2.1.2

**Status:** fixed in v2.1.2 · **v2.1.1 and earlier are affected — update.**

The full story, because it hid from everyone including us: the driver synthesises the
H.264 parameter sets, and the PPS hardcoded `num_ref_idx_default_active = 1` as a
"conservative default". Real encoders set it higher (broadcast content: 4; typical x264:
2), and slices rely on that default exactly once the decoder's reference buffer fills —
about half a second in. So every I-frame was pixel-perfect, playback *started* clean, and
the picture then drifted into ghosting. Short verification windows (ours included) sailed
past it, which is how it shipped: **v2.1.1's "correct from start" claim was measured on
12-frame windows and is wrong beyond the first GOP.** It also masqueraded as a
seek-only bug for a full day of investigation.

v2.1.2 learns the true defaults from the stream itself (any slice that doesn't override
them states them) and re-emits a corrected PPS once. Verified 0.0/255 across 144-frame
runs on broadcast-style and open-GOP reproducers, all seek cases included, plus the full
regression suite at the new 48-frame minimum depth.

If you saw ghosting or "flicker" on H.264 with any earlier version, it was this.

## KI-2: HEVC — FIXED, and now advertised (8-bit)

**Status:** fixed in v2.1.0; `HEVCMain` advertised since then · **Severity:** was total

HEVC had never decoded through this driver, at any bit depth — there was no HEVC bitstream
assembler, so the decoder received a stream it could not parse and returned empty (green)
buffers. The assembler now exists: VPS synthesised, SPS/PPS reconstructed from the VA-API
parameters, Annex B stitching, with two requirements found on hardware — `max_num_reorder_pics`
must be 0 for a stateless bridge, and the reference-picture-set count must be taken from
`num_short_term_ref_pic_sets` and never revised mid-stream (re-sending a changed SPS flushes
the decoder's picture buffer and destroys the references B-frames depend on).

Verified pixel-identical to software decode at 8-bit and 10-bit, with a full 12-minute
4096×1714 Main10 feature playing through end to end. **HEVC Main (8-bit) is now advertised
and hardware-decodes in both Firefox and Chrome.** Main10 is advertised since v2.1.3 — see KI-3.

## KI-3: 10-bit zero-copy display — FIXED in v2.1.3 (a mistyped fourcc, never the GPU)

**Status:** fixed in v2.1.3 · **v2.0.0 – v2.1.2 are affected — update.**

**What users saw:** 10-bit content (HEVC Main10, VP9 Profile 2, H.264 High10) never
displayed through the zero-copy path. mpv `--hwdec=vaapi` and Firefox silently fell back
to software decode; Chromium showed green. Earlier versions of this file blamed a
"panfork 16-bit texture wall" and declared the display path blocked until Mesa ≥ 25.
That diagnosis was wrong.

**Root cause:** the 10-bit `SEPARATE_LAYERS` export labelled the chroma plane with the
fourcc `0x36315247`. That spells `"GR16"`, which is not a DRM format. `DRM_FORMAT_GR1616`
is `fourcc('G','R','3','2')` = `0x32335247`. Mesa rejected every 10-bit UV plane with
`EGL_BAD_MATCH: unknown drm fourcc format` — a message that only appears with
`EGL_LOG_LEVEL=debug`. The luma plane (`R16`) was fine, so every consumer got a valid Y
plane and a refused UV plane, and each handled that its own way (fallback or green).

**Why it hid for three releases:**
1. mpv's format probe passed — the driver's pre-decode placeholder surface exports as
   8-bit (`R8`/`GR88`), so the probe never touched the 10-bit branch.
2. mpv 0.38 also mis-renders *software-uploaded* 10-bit frames on this GPU stack (a
   separate, real symptom), which made "16-bit textures are broken" plausible.
3. Nobody captured Mesa's own error text. `EGL_LOG_LEVEL=debug` names the failing check
   in one line. That is now a rule in AGENTS.md.

**How it was found (2026-09-06):** a forum report of `mpv --hwdec=rkmpp
--vf=scale_rkrga=force_yuv=auto` displaying P010 correctly on the same panfork stack.
mpv's `dmabuf_interop_gl` splits that P010 into exactly the `R16` + `GR1616` EGLImages
this driver exports — same GPU, same fourccs, same modifier — so the GPU was exonerated
and the descriptor was the only variable left. Modifier and buffer-allocator variants
changed nothing; the fourcc did.

**Measured on RK3588S (Orange Pi 5B, BSP 6.1, panfork Mesa 23.0.5), 4K HEVC Main10:**

| test | v2.1.2 | v2.1.3 |
|---|---|---|
| mpv `--hwdec=vaapi`, EGL import failures per 40 frames | 40 | **0** |
| mpv VO format | `yuv420p10` (software fallback) | **`vaapi[p010]` zero-copy**, correct picture |
| Firefox, Main10 | software fallback | **hardware, real time** (360 ten-bit surfaces in 35 s), correct picture |
| 8-bit H.264 / HEVC zero-copy (regression) | correct | correct |

**Menu:** Main10, High10 and VP9 Profile 2 are advertised by default from v2.1.3.
`RKVA_HIDE_10BIT=1` restores the 8-bit-only menu for a client that still cannot present
P010. These measurements were made on panfork (Mesa). On Arm's proprietary Mali GL driver,
clients that import P010 plane by plane draw it near-black — see KI-11.

**Reproduce the failure on an old build:** `EGL_LOG_LEVEL=debug RKVA_ADVERTISE_ALL=1 mpv
--hwdec=vaapi <main10 file> 2>&1 | grep "EGL user error"`.

---

## KI-4: Chromium-family UI flicker is not a driver issue

**Status:** upstream/GPU stack · **Severity:** cosmetic

Flickering while typing or redrawing UI in Chromium/Chrome comes from ANGLE
(mandatory in modern Chromium) on the panfork GPU stack, independent of video
decode. Firefox does not use ANGLE and is unaffected. If video *content* is
corrupt rather than the UI flickering, that is a different problem — please
report it.

---

## KI-5: HEVC slices that reference SPS-level reference-picture sets decoded with wrong references — FIXED in v4.0.0 (see also KI-22)

**Status:** fixed in v4.0.0 (2026-10-25) · **Severity:** was a wrong picture or a decoder stall · measured 2026-10-23, re-measured 2026-10-25

VA-API hands a decoder the parsed SPS fields but not its reference-picture-set tables. Slices that pick one of those
sets by index (`short_term_ref_pic_set_sps_flag = 1`), predict their inline set from one (`inter_ref_pic_set_prediction`),
or name long-term pictures through the SPS list (`lt_idx_sps`) could therefore not be reproduced: 3.5.0 sent an SPS with a
dummy set and the slice headers as they were, the hardware used the wrong references, and some streams stalled the
decoder (`AMP_A_Samsung_7`: one frame, then `SyncSurface: TIMEOUT`, 178 decoder resets over the suite). There is no
software fallback on that path.

Fix: the SPS the driver sends declares no sets and no long-term entries, and every independent slice segment header of a
non-IDR picture is rewritten with an explicit set built from `ReferenceFrames`: the short-term entries in the order the
standard defines, the long-term ones in the order the client's reference lists name them (the lists are built from that
order), with `delta_poc_msb_present_flag` only where two reference pictures share POC LSBs. The header is parsed up to the
reference-set part (the client's `st_rps_bits` gives the length of an inline set, so the SPS tables are not needed), the
rest of the header is copied bit for bit up to its alignment, and the slice data is appended untouched (entry points are
relative to it). Pictures and streams without SPS sets are sent as before.

Measured (Fluster, 2026-10-25) after the reference-set change alone: JCT-VC-HEVC_V1 17/147 → 128/147, no vector regressing;
52 decoder-reset lines in the kernel log in that run, 26 per core (3.5.0: 178 lines), all from six vectors of the PPS class below, which KI-22 then fixed: the final run
of both changes, kept in `evidence/2026-10-25-hevc-fluster/`, is 141/147 with no decoder resets. The RExt suite (4:2:2, 4:4:4,
12/16-bit, high throughput) stays at 2/49: those profiles are not advertised, ffmpeg falls back to software, and Fluster
records that fallback as an error (ffmpeg's own decoder passes 31 of them).
The 19 failures left after the reference-set change alone (6 after KI-22):
- The PPS and scaling-list class, 14 vectors: SLIST_A/B/C/D, DBLK_B, DELTAQP_A/B, INITQP_A/B, PPS_A, TILES_A/B, TSKIP_A — fixed by
  KI-22.
- Hardware or profile limits: PICSIZE_A/B (picture sizes the hardware refuses), TSUNEQBD_A (unequal luma and chroma bit depth).
- NUT_A, RPS_D and VPSSPSPPS_A fail in ffmpeg's software decode as well (its output does not match the reference), so they say
  little about the driver.

The long-term entries keep the original header's order (an explicit entry is matched to the client's pictures by its POC
LSBs) and carry their MSB cycle whenever it can be coded, so the decoder matches them by full POC. When a header cannot be
rewritten (none in the conformance suites), the picture is refused with a decoding error rather than sent with the wrong
references: the player drops the frame or falls back to software. One case VA-API cannot settle: entries the original coded through the SPS list
(`lt_idx_sps`) carry no LSBs, so those slots are filled with the remaining long-term pictures in the order of the client's
reference lists; with several such entries and `ref_pic_lists_modification` in the same slice the order can be wrong (the
client's lists are the modified ones). Such streams are rare (none in the conformance suite).

## KI-7: surface pool exhaustion on 4K in Chrome — FIXED in v2.1.4

**Status:** fixed in v2.1.4 · **v2.1.3 and earlier affected** (Chrome, 4K; other clients rarely)

**What users saw (forum report, 2026-09-07, google-chrome with the VA-API decoder, 4K 10-bit):**
```
vaapi_wrapper.cc: vaCreateSurfaces (allocate mode) failed, VA error: resource allocation failed
```
five times, then garbled video, then a green freeze.

**Root cause:** the driver kept a fixed pool of 64 surfaces. Chrome's Linux VA-API decoder
allocates one VA surface per output frame, sizes its frame pool at reference frames + 1 + a
renderer estimate, and holds frames while the compositor is busy; a 4K stream can exceed 64.
Worse, when a surface's private buffer could not be allocated the driver returned success
with an empty surface, so the client decoded into a half-built pool.

**Fix:** pool raised to 128, exhaustion logged loudly, and any allocation failure now rolls
back and returns `VA_STATUS_ERROR_ALLOCATION_FAILED`, so the client falls back to software
instead of corrupting. **Why not more than 128:** every surface carries a private
3-bytes-per-pixel buffer (19.7 MB at 4K) mapped through the Rockchip DRM IOMMU, whose
I/O-virtual space is 4 GB; measured on RK3588S, ~200 live 4K surfaces hit
`rockchip_gem_iommu_map: out of I/O virtual memory` and decode failed. 128 keeps 4K near
2.5 GB. Receipts: 89 live 4K surfaces clean; a 229-surface request fails cleanly with zero
decode errors and ffmpeg falls back.

---

## KI-6: Chromium builds that decode through libv4l-rkmpp do not use this driver — 10-bit aborted there (mitigated in the fork)

**Status:** historical for Pi Desktop — its Chromium moved to the VA-API route in Pi Desktop 2.0.3 and now uses this
driver (10-bit hardware decode with a correct picture, checked 2026-10-09). Still applies to Chromium builds that decode
through libv4l-rkmpp.

The `+rkmpp` Chromium shipped on Pi Desktop images (`chromium 132 …+rkmpp`) decodes video through **libv4l-rkmpp**, a V4L2 plug-in that talks to MPP directly. It
never loads `rockchip_drv_video.so` (verified 2026-09-06: no driver log across an 8-bit and a
10-bit playback, while the session journal shows `libv4l2` and `mpp` initialising inside the
Chromium process). Nothing in this driver's profile menu affects it.

**What was broken:** the PPA's plug-in advertised HEVC Main 10, H.264 High 10 and VP9 Profile 2
but outputs NV12 only, and aborted the whole GPU process on the first 10-bit frame:
```
chromium: ../src/libv4l-rkmpp-dec.c:247: rkmpp_apply_info_change:
  Assertion `dec->video_info.mpp_format == MPP_FMT_YUV420SP' failed.
GPU process exited unexpectedly: exit_code=6
```
(upstream issue #21, open since 2024).

**Mitigation, shipped in the images:** [defcom5-libv4l-rkmpp](https://github.com/defcom5-rockchip/defcom5-libv4l-rkmpp)
(fork of upstream master `c5bc0ae`) hides the 10-bit profiles so Chromium reports them
unsupported and falls back (software VP9; a media server transcodes HEVC), and replaces the
assert with error-flagged frames. Measured on RK3588S with `PlatformHEVCDecoderSupport` on:
8-bit HEVC 1080p in hardware (1543 frames / 25 s), 8-bit H.264 in hardware, 10-bit HEVC 4K and
VP9 P2 4K **0 GPU crashes** (was 1 per attempt).

**Still open:** hardware 10-bit in Chromium needs NV15 → NV12 on RGA3 inside the plug-in (the
RK3588 decoder cannot down-convert itself). Stock VA-API Chromium builds elsewhere go through
this driver instead and got the v2.1.3/v2.1.4 fixes.

---

## KI-8: undecoded surfaces were described as 8-bit — Chrome's 10-bit green — FIXED in v2.1.5

**Status:** fixed in v2.1.5 · **v2.1.4 and earlier affected** (Chromium with the VA-API decoder, mpv 0.36)

**What users saw:** Chromium (VA-API builds) playing 10-bit HEVC or VP9 Profile 2: garbled
frames, then a green screen, with `vaCreateSurfaces (allocate mode) failed` in its log. mpv
0.36 with `--hwdec=vaapi`: silent fallback to software on 10-bit.

**Root cause:** Chrome's decoder creates a surface, **exports it, and only then decodes into
it**. The driver decided "10-bit or 8-bit" from the last decoded frame, which did not exist
yet, so every export described a 10-bit surface as 8-bit NV12 (`R8`/`GR88`, byte pitch =
width). Chrome imported P010 pixels through that description. A tester's driver log showed it
exactly: 11,983 `CreateSurfaces2` calls, zero `10bit=1` exports. mpv 0.36's format probe does
the same export-before-decode and rejected the mismatch; Firefox and mpv 0.38 happened to
export after decode or tolerate the probe.

**Fix:** the surface remembers the bit depth it was **created** with (RT format
`VA_RT_FORMAT_YUV420_10` or a `P010` pixel-format attribute) and every description of it
(export, derive, get-image) follows that until a frame has been decoded. Verified with a
small libva test (`tests/va-export-before-decode.c`): a 10-bit surface now exports as
`P010` / `R16` + `GR1616`, pitch 2×width, before any decode; 8-bit surfaces unchanged.
Firefox regression: 201 ten-bit exports, no mismatch warnings.

---

## KI-9: libva cannot find the driver on Panthor / Panfrost GPU stacks without help — shipped fix in v2.1.5

**Status:** worked around in the package · **affects** images whose GPU is driven by the
mainline `panthor` (or `panfrost`) kernel driver with Mesa ≥ 24, e.g. Armbian vendor kernels
with the Panthor backport and a kisak Mesa

libva derives the VA driver name from the render node's kernel driver, so on those images it
looks for `panthor_drv_video.so` (or `panfrost_…`) and gives up, and mpv, vainfo and
GStreamer fall back to software while Firefox, which opens a different node, still works.
From v2.1.5 the package ships `panthor_drv_video.so` and `panfrost_drv_video.so` as symlinks
to the driver, so auto-detection succeeds. The equivalent manual fix on any version is
`LIBVA_DRIVER_NAME=rockchip` in the environment (Pi Desktop sets it system-wide).

---

## KI-10: VP9 reset storm after ~65,536 frames in one session — fixed in MPP (not in this driver)

**Status:** external, root cause found and fixed in MPP · **Severity:** frames lost until the player is restarted

Long VP9 playback (8- or 10-bit) broke after roughly **65,536 decoded frames in one session** — about 18 minutes at
60 fps — with `dmesg` filling with `mpp_rkvdec2 ...rkvdec-core: resetting for err 0x23` / `0x107` and frames silently
lost. **This driver is not involved**: it reproduces with Rockchip's own headless `mpi_dec_test`.

**Root cause (October 2026):** VP9 has no picture order count, so MPP's parser labels frames with a counter that never
wraps, and the RK3588's two decoder cores behave as if they compare those labels in 16 bits when one waits for a frame
on the other. Once the counter passes 65,535 the wait breaks. Upstream MPP had hidden this by keeping one VP9 frame in
flight on RK3588 (`support_fast_mode = 0`; the cores still alternate); the Ubuntu-Rockchip PPAs and Jellyfin's bundled
MPP revert that guard, run two frames at once and so hit the fault. Keeping the counter within 16 bits removes it with
two frames in flight: in its first form (`+pd33`, two tasks) 77,400 decoder jobs with zero resets and about 27 % more
10-bit throughput than the one-frame guard (Orange Pi 5B, `mpi_dec_test`); Chromium, Firefox and mpv ran 4K60 VP9 past
the old failure point with no resets, and the same change ran clean on an RK3588 (Orange Pi 5 Plus).

**Fix:** librockchip-mpp1 `1.5.0+git20260805.a8b19653+ds-0ubuntu1~rk1+pd33` or later (Plaid Pi; patch 0008 in its
source package). `+pd34` carries the form Rockchip's reviewer asked for in
[rockchip-linux/mpp PR #976](https://github.com/rockchip-linux/mpp/pull/976): no RK3588 exception, MPP's default task
count. On synthetic 4K60 clips it decodes at 214 / 233 fps (10-/8-bit) against 149 / 181 with the guard, and ran
201,600 frames through three wraps at 214 / 231 fps with 0 resets (`mpi_dec_test`, Orange Pi 5B). Rockchip reproduced
the fault and says the change will go through its internal Gerrit review when merged; the PR is still open. `+pd35`
(the `+pd34` VP9 fix plus AV1 film grain) is published for Ubuntu 24.04 and 26.04 at
https://github.com/defcom5-rockchip/mpp/releases/tag/pd35: `sudo apt install ./librockchip-mpp1_…_arm64.deb` (exact
file names per Ubuntu release, and the Plaid Pi 5.0 case, in the release notes). Any MPP with upstream's one-frame
guard is also safe, at the lower throughput.

**Workaround** if you cannot change the library — costs ~17 % decode throughput, lost at reboot:

    echo 1 > /proc/mpp_service/rkvdec-core1/disable_work

---

## KI-11: 10-bit draws near-black on Arm's proprietary Mali GL driver — external

**Status:** GL driver bug, not this driver · Mesa (panfork) was unaffected in our tests

Arm's proprietary Mali GL driver (libmali g24p0) imports a `DRM_FORMAT_R16` dma-buf as an integer texture
(`GL_R16UI`), and a normal shader sampler reads it as 0. Clients that import a P010 frame plane by plane — mpv's
VA-API zero-copy path and Firefox — therefore draw 10-bit video with no brightness: near-black, only colour left. The
decoded frames are correct; copy-back draws them right. The newer g29p1 driver is worse: it imports the chroma plane
(`GR1616`) as an integer texture too. Chrome and Chromium draw 10-bit correctly on the same driver (checked by eye
with a VP9 Profile 2 clip), probably because they import the whole frame, which the driver converts correctly.

**Fixes:** mpv 0.41 with the fork's patches (Plaid Pi's `+pd1`/`+pd2`) queries the texture's internal format after the import
and samples an integer luma plane as such in the shader (no copy; the refused 8-bit chroma plane is copied). Firefox: Plaid Pi
loads a small library (libpidesktop-ffmali) as Firefox's EGL/GL library that redoes the imports, so the unmodified Firefox
works; a Firefox patch with the same check in `DMABufSurfaceYUV::CreateTexture()` is under review (Bugzilla 2078820) — 10-bit VP9 Profile 2 and AV1 then draw correctly from hardware (checked by eye; HEVC Main10 uses the same import path and is expected to follow, not yet checked).

**Workarounds for unpatched players:** mpv `--hwdec=vaapi-copy` (still decoded in hardware). For a client that cannot
be told to copy, set `RKVA_HIDE_10BIT=1` in that client's environment only, for example `env RKVA_HIDE_10BIT=1 firefox`:
it then decodes 10-bit in software and keeps 8-bit in hardware. From v3.0.0 the switch also covers AV1 (8- and
10-bit AV1 share one VA profile, so the driver answers 8-bit only for every profile and refuses a 10-bit AV1 picture
before the decoder sees it; the client falls back to software). Don't set it system-wide; any value, even `0`, hides 10-bit.

---

## KI-12: abandoned decoders, several decoders or threads at once — green, black or wrong frames, crashes — FIXED in v2.5.0

**Status:** fixed in v2.5.0 · **v2.2.0 and earlier affected**

- **A player that abandons decoders**, one after another: mpv trying zero-copy, giving up and destroying its decoder
  within a fraction of a second left about 70 MB of decoder buffers mapped at 4K each time. A looping player exhausted
  the video decoder's IOMMU after about 55 attempts and the picture went green.
- **Several decoders on one VA display**, as in Firefox's media process (one display for all videos on a page):
  decoders starting at the same moment could claim the same internal slot. Frames went to the wrong decoder (black or
  green tiles), or the process crashed.
- **Several threads**, as in ffmpeg 8 (decoding and frame download on different threads): image and slice buffers
  created on different threads could collide ("invalid VABufferID", I/O errors, heap corruption).

Measured on an Orange Pi 5B. Four 10-bit decodes on one VA display, every frame compared with a software decode:
bit-exact in 55 of 55 runs on the release candidate and 15 of 15 on the final code with hardware decode forced
(2.2.0: 0 of 20). Abandoned-decoder loops: 10,923 decoders in 60 minutes on the candidate and 1,857 in 10 minutes on
the final code, with the number of held decoder buffers staying flat (2.2.0: 273 held after 30 seconds).

---

## KI-13: AV1 — what the hardware path does not do (v3.0.0)

**Status:** limits, by design or by the hardware · the size-change bullet fixed in v4.0.0 (2026-10-25) as far as the driver can · decode is otherwise bit-exact against dav1d

- **Film grain needs the MPP fix.** MPP's av1d HAL never set the register that turns grain synthesis on (rockchip-mpp
  issue #974; a pull request with the one-line fix is prepared, 2026-10-25). With MPP up to `+pd34` a stream with
  `apply_grain` decodes to the clean reference picture; with Plaid Pi's MPP `+pd35` (published 2026-10-25, defcom5-rockchip/mpp release `pd35`) the hardware
  applies the grain, bit-exact
  against dav1d on 12 streams (446 frames) including inherited parameters, 4K60 and AFBC output. No player adds grain a
  second time on this path: ffmpeg's hwaccel sets `apply_grain` only when it does not export the grain itself, and mpv's
  `film-grain=cpu` is the only mode that renders grain on the Mali driver (measured 2026-10-24). `RKVA_AV1_NO_GRAIN=1`
  switches it off for a decode.
- **Tiny frames and spatial layers.** 21 of libaom's 36 tiny-frame vectors (`av1-1-b8-01-size-*`, both dimensions
  ≤ 66 px) and the two spatial-layer vectors (`svc-L2T*`) fail on the decoder itself: the raw MPP decoder, fed the
  original stream, does not match dav1d on them either (same mismatch counts for the size vectors; for svc the raw
  decoder drops a frame and differs on another, the driver differs on all eight). Not met in practice (web video
  starts at 144p).
- **A frame-size change inside one VA context** (libaom `sizeup`/`sizedown`: 352×288 ↔ 1280×720 at a key frame with a
  new sequence header) — **fixed in v4.0.0 as far as the driver can** (2026-10-25, `evidence/2026-10-25-av1-sizechange/`).
  MPP itself decodes both vectors bit-exact (20/20 frames each, `mpi_dec_test` against libdav1d; the 3.5.0 note that the
  raw decoder failed `sizeup` compared against a reference ffmpeg had silently rescaled). Through the driver, `sizedown`
  is 20/20 bit-exact. `sizeup` depends on the client. ffmpeg's AV1 decoder keeps its 352×288 surface pool across the
  change (the driver log shows only 352×288 surfaces being created): its `get_pixel_format()` returns early when the
  pixel format is unchanged, so `ff_get_format` — which would drop and recreate the pool, as it does on an H.264/HEVC
  SPS change — is not run again (`libavcodec/av1dec.c`, the same in ffmpeg 8.0 and 9.1). It then decodes the 1280×720
  pictures into those surfaces and downloads them through an image of the old size; with 3.5.0 that read past the
  image (wrong pictures with heap bytes in them, and a segfault in 3 of 20 runs of Fluster's command — measured
  2026-10-24, maintainer's notes). The driver now looks at the surface before it decodes. A client that exports its
  decoded surfaces anew for every frame and did not import them at creation gets a surface of the new size: measured
  with mpv `hwdec=vaapi`, whose sampled frames 12, 15 and 20 after the change come out at 1280×720 with 45.9 dB
  against libdav1d — the figure a known-good 1280×720 frame scores through the same screenshot path (its own 352×288
  frames score 42.4 dB). Firefox uses the same export path; browsers create a new decoder on a resolution change
  anyway, and these vectors do not. A client that downloads through `vaGetImage` (ffmpeg, mpv `hwdec=vaapi-copy`), or
  that imported its surfaces once at creation (Chromium, GStreamer — both recreate them themselves), has the picture
  refused: ffmpeg prints `resolution not supported` for the seven coded 1280×720 pictures (`-threads 1`) and keeps
  running — it still emits three more frames after the refusals (show-existing-frame headers, which never reach the
  driver), and those are wrong; 10 of 10 runs of Fluster's command give the same output, none crashes. mpv with
  `vaapi-copy` falls back to software decoding for the rest of the file after the first refusal.
- **Refused, so the client falls back to software:** Profile 1/2 (4:4:4, 4:2:2), 12-bit, monochrome, super-resolution
  frames, large-scale tile frames, switch frames, more than 64 tile columns or rows. ffmpeg's hwaccel path (`-c:v av1 -hwaccel vaapi`) reports an error instead of falling
  back — use `-c:v libdav1d`; players that pick libdav1d themselves fall back cleanly.
- Chromium's `48delayed` stress vector: 27 of 557 frames differ in its last 30, where the raw MPP decoder diverges
  from dav1d as well.

Conformance runs (Fluster, `ffmpeg -hwaccel vaapi`; every failure except monochrome and the two size-change vectors
attributed against the raw decoder — `sizeup` was once attributed to it, retracted above; Fluster's command rescales
after a size change, so both still count as failures there although the driver decodes `sizedown` bit-exact):
libaom AV1-TEST-VECTORS 213/242, Chromium 10-bit 22/23, Chromium 8-bit 9/13 — files and the attribution table in
`evidence/2026-10-11-av1-fluster/`, scripts in `tests/av1/`. Re-run 2026-10-25 with the v4.0.0 tree and MPP `+pd35`
(`evidence/2026-10-25-full-regression/`): 215/242, 23/23, 11/13 — the three film-grain vectors now pass, nothing else
moved; the decoder resets during that run all come from the tiny-frame vectors above.

## KI-14: AV1 decoded twice per early-synced picture without Plaid Pi's MPP (v3.5.0)

**Status:** by design; fixed where MPP has the feature

VA-API never tells the driver `refresh_frame_flags`; it is read from the next picture's reference map. A client that
syncs each picture before submitting the next (Firefox, FFmpeg's download path) therefore forces an early decode
with refresh 0. With librockchip-mpp1 `1.5.0+git20260805.a8b19653+ds-0ubuntu1~rk1+pd32` or later (Plaid Pi; patches
in its source package) on RK3588, MPP keeps that decode and the driver commits its reference slots afterwards: one
AV1-engine job per picture. With any other MPP (stock, distro, non-RK3588) the driver decodes such a picture a second
time with the real mask: correct, but about 1.5 jobs per picture — at 10.5 ms per 4K job that is nearly the whole
16.7 ms 4K60 frame budget. With 3.0.0 Firefox dropped most 4K60 AV1 frames there and switched to software; 3.5.0 on
such MPP builds has only been measured through ffmpeg (same speed as 3.0.0), not in Firefox. `RK_VAAPI_LOG` says which
path is in use ("deferred refresh available" / "off (this MPP lacks it ...)" — the only proof that the patched MPP is
active; a package version alone is not); `RKVA_AV1_NO_DEFER` (any value) forces the re-decode.

**Workaround:** install Plaid Pi's MPP (`+pd32` or later) on RK3588 — published for Ubuntu 24.04 and 26.04 at
https://github.com/defcom5-rockchip/mpp/releases/tag/pd35. Firefox tip: `media.video-queue.hw-accel-size` = 10
in about:config lets Firefox queue more decoded frames (YouTube 4K60 AV1 drops went from about 8 % to 1.2–1.5 % after
start-up on an Orange Pi 5B).

## KI-15: AV1 in Chrome/Chromium with other MPP builds — the newest picture waits for the next (last frame, WebRTC) (v3.5.0)

**Status:** fixed with Plaid Pi's MPP · open with other MPP builds, same as 3.0.0

The driver learns a picture's `refresh_frame_flags` from the next picture, so it holds the newest picture until its
successor arrives, unless the client waits on it (vaSyncSurface, or an export after decoding), which forces an early
decode. FFmpeg, mpv and Firefox wait on every picture. Chromium waits on a surface only when it imports it.

With librockchip-mpp1 `+pd32` or later on RK3588 (the deferred refresh of KI-14), 3.5.0 decodes every shown picture of
such a client at once (refresh 0, slots committed later: one MPP job per picture), so nothing is held and the last
frame of a stream comes out right. With any other MPP, decoding every picture early would mean decoding it twice, so
there the newest picture is still held: the last frame of a non-looping AV1 video in Chromium shows the surface's old
content, and low-delay playback (WebRTC, WebCodecs) may show stale frames. 3.0.0 behaves the same way.

**Workaround:** Plaid Pi's MPP (`+pd32` or later) on RK3588 — published for Ubuntu 24.04 and 26.04 at
https://github.com/defcom5-rockchip/mpp/releases/tag/pd35.

## KI-16: AV1 in Chrome/Chromium — a band of an old frame in demanding scenes, composited before the picture had landed — FIXED in v5.0.0

**Status:** fixed in v5.0.0 (a dma-buf write fence, below) · start-up flicker fixed in 3.5.0 · the mid-stream case
measured on 4.5.0's import path 2026-12-02 and its fix measured 2026-12-03 to 12-05 (5.0.0: 267 flashes per six-minute
run of hard scenes without the fence, 0–1 with it in seven runs, no more dropped frames than without it, no freeze;
no flicker seen by eye with an MPP build not published yet; the first build left 42–66 on the same stretch, the
second 21–40; the release code (rc2 plus review fixes) re-run with the unpublished MPP: 0, 0, 0 in three runs, 0.8–1.0 %
dropped; measured in Chrome, Chromium takes the same path but was not run; details in
`evidence/2026-12-03-write-fence/`)

Chrome and Chromium never wait for a picture they decoded: they sync each surface once, when they import it, and
composite its dma-buf whenever the picture is due; vaapi_wrapper.cc even notes that vaEndPicture "should not be
blocking ... evidence points to it actually waiting". Neither MPP nor, up to 4.5.0, the driver put a dma-buf fence on
the buffer, so a buffer composited before the picture has landed in it (decoded by MPP and, for a buffer the browser
imported, copied there by the driver) shows its previous content (or green on a surface's first use).

- **Playback start and quality switches — fixed in 3.5.0.** A new decoder (start, every YouTube quality step) decodes
  its first 25 shown pictures before vaEndPicture returns (`RKVA_PACE_START`). 3.0.0 and the 3.5.0 release candidates
  flickered there. Measured on an Orange Pi 5B with Chromium 154 and MPP `+pd32`: first plays of the Big Buck Bunny
  4K60 AV1 film with a scanout checker (every vblank of the composited screen): glitches in the first 6 s in 6 of 10
  launches with the earlier candidate, none seen in 10 with 3.5.0; a Media Source Extensions 1080p→4K start/switch
  frame checker: 0 bad frames in every start and switch window. Not measured with other MPP builds (there the start
  window re-decodes instead).
- **Mid-stream (3.5.0 to 4.5.0; fixed in 5.0.0, below).** When Chromium's renderer runs dry — a heavy 4K KEY frame (100-155 ms in
  the decoder), a hard stretch of the video — it shows each picture as soon as it has it, sometimes before the decode
  has landed: one old frame for one or two screen refreshes, occasionally in 4K60 tests (the 3.5.0 candidates alike;
  3.0.0 showed more). 3.5.0 also closes one driver-side way for this to happen (a frame finishing after its surface was
  re-targeted), so it may now be rarer. Waiting for every picture (`RKVA_PACE_START=all`) closes it but drops 17-22 % of 4K60
  frames. 5.0.0 puts a dma-buf write fence on the buffer instead (below; on Panthor; Rockchip's Chromium patches
  report the Mali blob's implicit sync as unreliable, and that stack was not tested). Firefox, mpv and FFmpeg wait on
  their pictures and are not affected.
- **Measured on the import path (4.5.0, KI-23), 2026-12-02: not rare in demanding scenes.** Orange Pi 5 Plus (Plaid Pi
  Plus 7.5 image, Mesa Panthor, MPP `+pd35`), Chrome 158, YouTube 4K60 AV1 8-bit. In every run that flickered YouTube
  had started the video in VP9 or H.264 and then switched to AV1, the case in which Chromium imports its own buffers
  and the driver copies each picture into them (KI-23); these runs had no driver log, and a stream without a codec
  switch was not checked. A recorder that reads the composited screen's buffer at every screen update (page flip)
  caught, in about 30 s of the test video's hardest scenes, 152 updates whose flashing band matched a picture shown
  earlier (median 5 updates back, 90 % within 28, at most 169) while the rest was already the new picture, and 30 more
  in another heavy scene of about 33 s. The match test is a band at least three times closer to an earlier picture than
  to the previous one, on a 32×18 grid of sample points; 87 of the 152 matched exactly at those points. The band was
  mostly the lower part of the picture, now and then all of it: the copy into Chrome's buffer runs from the top down,
  and Chrome composited the buffer before it had finished. None in the calm scenes. Firefox, same scenes: none (under
  the recorder it showed fewer screen updates, about 29 a second against Chrome's 52-59). The recorder's own load may
  raise the rate; by eye the flicker is plainly visible without it, in Chrome and (by eye only) Chromium. With
  `RKVA_PACE_START=all` the flicker was gone by eye in our test, but on the same stretches 12-25 % of the frames
  dropped (up to 38 % in a 10-second stretch) where the default dropped 0-1 %; the hardest scene, which drops 21 % with
  the default, dropped 39 %. There the AV1 decoder's interrupt rate was 56-62 a second with the default and 49-56 with
  the setting, and in one of the two runs YouTube stalled to buffer (by eye). The October trade-off again, so the
  default stays. The fix must keep the decoder running ahead and still stop the browser compositing an unfinished
  copy: a write fence on the imported buffer that the compositor waits for (Mesa Panthor, KWin and the display
  controller honour dma-buf fences), or a copy fast enough to land first.
- **Fix (v5.0.0): a dma-buf write fence on the client's buffer.** Before an AV1 picture goes to MPP, the driver attaches
  a `vgem` fence (the kernel's virtual GEM driver; the buffer is PRIME-imported into its node, then
  `DRM_IOCTL_VGEM_FENCE_ATTACH` as a WRITE fence) to the buffer the picture will land in — an imported surface, or a
  placeholder the browser exported before decoding — and the output thread signals it once the copy is in the buffer.
  Mesa Panthor waits on a buffer's write fences at every GPU submit, KWin and the display controller follow the same
  fences, so the browser shows the picture only when it is complete; no browser change, no `vaSyncSurface`. The copy
  itself waits for nothing while its fence is on the buffer (vgem attaches a write fence only while nothing else is
  pending on the buffer, so a successful attach proves the buffer quiescent; later GPU reads queue behind it). A
  picture whose attach finds GPU jobs still reading the buffer's previous picture (vgem refuses with `-EBUSY`; 0.6–0.8 %
  of pictures in Chrome) gets its fence through the dma-buf's sync-file interface instead (Linux 6.0+): the
  driver takes a snapshot of those readers (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`), attaches its vgem fence
  as a READ fence (vgem allows that while only readers are pending) and imports everything back as WRITE fences
  (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`); later GPU reads then wait for the copy, and the copy waits for the snapshot's
  readers only, which were submitted before the fence existed and so cannot wait on it (through the GPU's queue order
  one can still sit behind a job that waits on another of our fences; the 40 ms bound below covers that).
  If that fails too, the picture is copied unfenced after a bounded wait for its readers. Fences are released on every path a picture can take (copy done, surface
  re-targeted, nothing coming for it, teardown, a 500 ms watchdog; vgem's own expiry is 10 s). One vgem fd per
  decoder, re-opened after 20000 fences, because vgem keeps a signalled fence's id until the fd closes. Measured
  2026-12-03 on the Orange Pi 5 Plus (Plaid Pi Plus 7.5, Mesa Panthor, Chrome 158, GPU sandbox on, 3840×2160@120),
  YouTube's own 4K60 AV1 stream through a page that reproduces its VP9→AV1 switch and keeps an audio clock, scanout
  recorder on, positions 38:45–42:55: stale-band flashes 267 without the fence, 43 with the first build (eagle 75 → 11,
  snow 175 → 30), dropped frames 3.9 % in both, 14,235 fences attached, 165 refused busy, 0 failed (fence counts from
  the driver's summary line, written every 600 pictures). Of the 43, 34 had a busy picture's unfenced copy ending
  60 ms before to 25 ms after them, and 8 only a copy on one of the placeholder
  surfaces Chromium adds after the switch, which that build did not fence (the second build does). The soak's first
  run on that build (the longer 2290–2655
  stretch, 365 s) gave 49 flashes, 3.0 % dropped, and two stalls of 10 s: an unfenced copy waiting for a GPU job
  that was itself waiting on one of our fences on another buffer, which only the same output thread signals, after
  that copy; vgem's 10 s expiry broke both (nine times in the six soak runs). The second build bounds that wait
  (40 ms, then it releases the decoder's pending fences). Its re-run (2026-12-04, 2290–2655, a fresh Chrome per run):
  250 flashes with the fence off; 26–40 in six runs with it on, 21 with rc1 and `RKVA_FENCE` unset (the default),
  35 in a run that starts in AV1 (no VP9 lead-in: 26 placeholder surfaces, all fenced); dropped frames 2.4–2.9 %
  with the fence, 3.0 % without; no stall over 0.5 s in 49 minutes of video; 0 failed, 0 late, 0 expired; kernel
  memory flat. What it leaves is the busy pictures: 0.6–0.8 % of pictures find GPU jobs still reading the buffer at
  attach and are copied unfenced, and about 1 in 5 of them flashes (183 of the 202 flashes in the six runs had such a
  copy in the window). 5.0.0 (test build 4.6.0-rc2) fences those as well, through the sync-file path above. Its runs
  (2026-12-05, the same stretch, page and recorder, a fresh Chrome per run): stale-band flashes 267 with the fence off;
  0, 0, 0, 1, 1, 0 and 0 in seven runs with it on (the last starting in AV1); all 1,152 busy pictures fenced through a
  sync file, none unfenced (Chrome's GPU reads carry READ fences, as the path needs); the copy's wait for those readers
  6–7 µs in the typical case, 7.7 ms at most, never at its 40 ms bound; dropped frames 2.6–2.8 % with the fence, 2.7 %
  without; no stall over 0.5 s; kernel memory flat. Three more runs with an MPP build not published yet (`+pd36`)
  left 2, 0 and 0 flashes and dropped 0.8–0.9 %. The flashes left had only fenced copies near them and were small:
  each repeated the picture just before the previous one, differing from it by 0.9–6.7 on the recorder's scale, while
  the fence-off flashes show pictures 1 to 14 or more screen updates old and differ by 6.5 and up (median 16.7). Most
  likely a repeated frame that the recorder's test catches, not an unfinished copy. By eye (2026-12-05, the same
  stretch with the rc2 binary, the code of 5.0.0, at 3840×2160@120, sound on, the unpublished MPP `+pd36`, no
  recorder): no flicker in either scene ("no flicker with fix on", said during the eagle;
  "the snow looked clean too"). That viewing dropped 1.0 % of its frames (none in the eagle), with no stall, and all
  88 busy pictures were fenced through a sync file.
  Needs `vgem` loaded before the browser starts (Chromium's GPU
  sandbox lists the render nodes at start); without it the driver logs "no vgem render node" and behaves as 4.5.0.
  `RKVA_FENCE=off` restores 4.5.0's picture path (so does `RKVA_SYNC_POLL=1`, which has no output thread to signal
  the fences). Not covered: Chromium (same path, not run); GStreamer, which also
  exports its surfaces before decoding and so gets the fence (not run); a stream with film grain (the fence goes on
  the display surface there, by design, untested); the Mali blob stack and the RK3588S boards (Panthor on the Orange
  Pi 5 Plus only). Firefox, mpv and FFmpeg were not re-measured for 5.0.0.

---

## KI-17: H.264 streams with custom scaling matrices decode wrong (all High-profile depths), and High 10 initial QP — FIXED in v4.0.0

**Status:** fixed in v4.0.0 (2026-10-25) · **Severity:** was a wrong picture · measured 2026-10-23, re-measured 2026-10-25

`h264.c` rebuilt the SPS/PPS it sends to MPP with `pic_scaling_matrix_present_flag = 0` and never read
`VAIQMatrixBufferH264`, so the hardware dequantised every High-profile stream with flat matrices: streams that carry custom
matrices (x264 `--cqm`, many Blu-ray and broadcast encodes, the JVT FRExt vectors) came out slightly wrong at every bit depth.

Fix: the client's scaling lists (VA-API hands them over in raster order; ffmpeg resolves the SPS/PPS fall-back rules before
it fills the buffer) are written into the PPS as explicit `pic_scaling_list` entries in zig-zag order whenever they are not
flat. With it, the PPS is now rebuilt for every picture and sent whenever it differs from the one MPP has, under the
`pic_parameter_set_id` the slices name: streams that switch PPS ids or change a PPS between pictures (weighted prediction,
QP offsets, CABAC/CAVLC) are right too. A PPS with eight explicit lists of extreme values is about 440 bytes, and the writer
reserves twice that for escaping; the first version of the fix silently dropped such a PPS because its buffers were 512
bytes (FRExt1/FRExt3_Panasonic), so the buffers are 2 KB.

Measured on the JVT suites through `ffmpeg -hwaccel vaapi` (Fluster, 2026-10-25, `evidence/2026-10-25-h264-fluster/`): JVT-FR-EXT 27/69 → 67/69, JVT-AVC_V1
74/135 → 111/135 together with KI-20 and the slice fix of KI-21, no vector regressed. Of FR-EXT's 69 vectors, 21 are
High 4:2:2 (8- and 10-bit): ffmpeg never offers 4:2:2 H.264 to VA-API, so it decodes them in software and they pass with
any driver (checked: no decode context is opened for `Hi422FR1_SONY_A`). The hardware share of the suite is its 48 4:2:0
vectors — 6 of them bit-exact with 3.5.0, 46 after these fixes, 48 after the High 10 fix below. (Corrected 2026-10-25:
the 4.0.0 release text counted the 21 software decodes in both columns as "27 → 69".)

**High 10 initial QP (same day):** the two High 10 vectors FREH10-1/2 still failed at that point, and every High 10 stream
played through an ffmpeg-based player came out slightly off (wrong quantiser). ffmpeg's decoder keeps the initial QP
already shifted into the 10-bit range — the stream's value plus 12 (QpBdOffsetY, 6 per bit of depth above 8; the same
for `init_qs`) — and its VA-API hwaccel passes that internal value on (`h264_ps.c`, `vaapi_h264.c`, unchanged through
ffmpeg 9.1; its NVDEC and Vulkan back-ends subtract it again), so a High 10 PPS rebuilt from it carried an initial QP 12
too high; GStreamer and Chromium send the coded value (by reading
`gstvah264dec.c` and Chromium's `h264_vaapi_video_decoder_delegate.cc`; neither was run here, and stock Chromium does not
offer High 10 H.264 to VA-API at all). The number alone cannot tell the two apart, so the driver recognises the client:
Chromium's GPU process or its out-of-process video decoder by its command line, GStreamer by its symbols, everything
else (ffmpeg, mpv, Firefox, Kodi, VLC) as ffmpeg-style. The decision is made when the driver loads (before Chromium's
sandbox closes `/proc`), `RKVA_H264_INITQP=coded|ffmpeg` overrides it, and the choice is written to the driver log. The
value itself settles it when it can: for 10-bit a coded `pic_init_qp_minus26` is at most 25 and an ffmpeg-style one at
least −26, so a value outside the overlap overrides the guess for that stream (logged once). Should ffmpeg ever correct the value upstream, `coded` is the switch to flip.
With it, JVT-FR-EXT is 69/69 (48/48 on the hardware) and JVT-AVC_V1 unchanged at 111/135; the same suite with `RKVA_H264_INITQP=coded` (the
wrong setting for ffmpeg) is back to 67/69 with FREH10-1/2 failing (`evidence/2026-10-25-h264-fluster/item3-high10-initqp/`,
both runs).

Found on the way: **monochrome (4:0:0) High streams crashed ffmpeg** (HPCAMOLQ/HPCVMOLQ_BRCM_B; HPCVMOLQ crashed with 3.5.0 too).
MPP returns a luma-only frame for them and the driver copied a chroma plane the frame does not have, past the end of the
buffer. The copy now fills the surface's chroma plane with grey; both vectors decode bit-exact.

The 3.5.0 entry under this number said that Firefox decodes High 10 in software and that the hardware output differed from
software. Both parts were this bug: Firefox 157 does decode High 10 on the hardware (2026-10-25, a 1920×1088 High 10 clip:
one H.264 context, 360 frames through the driver, ffmpeg-style initial QP applied), so every High 10 stream it played was
slightly wrong until the fix above. Chromium hands High 10 H.264 to its software decoder and never opens a VA context for it
(same session, same clip). Checked by eye on 2026-10-26 with Firefox 159 on a Plaid Pi 6.0 image (a 1080p60 High 10 clip
encoded from real footage): decoded on the video engine (Firefox's media process held the decoder, about 8 % CPU), normal
colours, no blocking or smearing. The path is ffmpeg's, which the FR-EXT vectors cover bit-exact.
`evidence/2026-10-25-full-regression/browsers.txt`, `evidence/2026-10-26-byeye/`.

## KI-20: interlaced H.264 (field pictures, PAFF, MBAFF) was mostly refused — FIXED in v4.0.0, output is weaved

**Status:** fixed in v4.0.0 (2026-10-25) · **Severity:** was no hardware decode for interlaced streams · re-measured 2026-10-25

Three things were wrong, none of them in the hardware:

- **Two Begin/EndPicture rounds for one frame.** A VA-API client decodes the two fields of a frame into the same surface
  with two pictures. The driver treated the second as a new picture: it bumped the surface's generation (the packets carry
  it in the PTS, and MPP tags the pair's output with the second field's PTS, so the output looked stale and was dropped) and
  queued the surface twice. The second field of a pair now keeps the surface state and the queue entry of the first.
- **MPP deinterlaced on its own.** MPP's decoder is created with `base:enable_vproc = MPP_VPROC_MODE_DEINTELACE`: a field
  pair came back through its IEP deinterlacer, as one or two frames per pair that never equal the decoded picture. The
  driver turns that off; a VA-API client expects the decoded frame, one per picture pair.
- **The option was set but not applied.** The driver built its `MppDecCfg` from `mpp_dec_cfg_init()` instead of the decoder's
  live configuration, and MPP applies only values that differ from what the object holds, so turning a default-on option
  off was a no-op. It reads the live configuration first now (this also means `base:split_parse = 0` was never applied
  before; MPP accepted our per-picture packets either way).

What this means for players: interlaced H.264 (DVB/ATSC recordings, DVD/Blu-ray remuxes) now decodes in hardware and comes
out **weaved**, as every other VA-API driver delivers it; the player has to deinterlace. This driver has no
deinterlacing filter, so the `vaapi` deinterlace filters of mpv, ffmpeg and GStreamer are not available. (The video
processing entrypoint of 5.5.0, for Chromium 160, KI-25, is a scaled copy with no filters, and is offered to Chromium
only.)
mpv 0.41 does not deinterlace by default; with `--deinterlace=yes` (or `auto`) it tries `vavpp`, logs that it failed, and
falls back to downloading the frame and running `bwdif` in software, which works at a copy per frame (`hwdec=vaapi-copy`
avoids the detour). Do not set `RKVA_VPP=1` for mpv: by mpv's code (`vf_vavpp.c` and `f_auto_filters.c`, 0.41) `vavpp` then starts, finds
no deinterlacing filter, and passes interlaced frames through as they are, with no fall-back to `bwdif`. Tried on the
board on 2026-12-07 with the test build of the entrypoint and mpv 0.42 on an interlaced 1080i H.264 clip: the driver
logged one video processing context and no blits, `bwdif` was not used and mpv's CPU load fell to 36 % (both runs), from
163 to 187 % in the runs without the entrypoint (two with 5.0.0, two with the test build as it comes), so the frames
went to the screen as decoded (by the logs; no comb lines were visible in the one frame grabbed, which has little
motion in it). Chromium and Chrome never reach the driver with interlaced H.264: their own decoder refuses it and
they decode in software, as before. Firefox should decode it in hardware now and show it weaved, as it showed the software
decode before (not measured).

Checked by eye on 2026-10-26 (Plaid Pi 6.0 image, a 1080i H.264 clip encoded from real footage, MBAFF, top field first):
plain mpv decodes on the video engine at about 0.36 cores and shows comb lines on moving edges; with `--deinterlace=yes`
the decode stays on the video engine, the comb lines are gone, and the software deinterlace brings mpv to about 1.1–1.5
cores. `evidence/2026-10-26-byeye/`.

Measured (Fluster, 2026-10-25): of the 58 JVT-AVC_V1 and FR-EXT vectors whose names mark field, PAFF or MBAFF coding (list in
`evidence/2026-10-25-h264-fluster/`), 52 pass on the hardware, 31 of them for the first time. Still failing:
Sharp_MP_Field_1/2/3 and Sharp_MP_PAFF_1r2/2r (picture order count type 1, whose offsets VA-API does not carry) and
CVFI2_SVA_C (not investigated).

## KI-21: a few H.264 parameter cases differ from a software decode (v3.5.0) — mostly fixed in v4.0.0

**Status:** open for the remaining cases · **Severity:** wrong picture on specific streams · measured 2026-10-23, re-measured 2026-10-25

Fixed by the per-picture PPS of KI-17: explicit weighted prediction (CAWP1/5, CVWP1/5), QP and chroma-QP offsets (CACQP3,
CVCANLMA2), several PPS ids (MPS_MW_A, HCHP1). Fixed separately: **pictures with several CAVLC slices** (BA1_FT_C, BASQP1,
CI1_FT_B, SL1_SVA_B, SVA_Base_B, SVA_CL1_E, SVA_FM1_E, CVFC1_Sony_C, and the CVFI1/CVFI2/CVNLFI1/CVNLFI2 Sony field vectors). ffmpeg hands the driver each slice NAL up to the next start
code, and when that start code is the 4-byte form its first zero stays on the previous NAL; a software decoder ignores the
trailing zero; the hardware parsed CAVLC slices wrongly with it (the twelve vectors above, none of them CABAC). The driver strips trailing
zero bytes from slice data before it sends them.

Still open (JVT-AVC_V1 2026-10-25, 24 failing vectors): picture order count type 1 (BAMQ2, NLMQ2, LS_SVA_D, MR9_BT_B, the
Sharp field vectors; the offsets are not in the VA-API picture parameters, a fix rewrites the slices to type 0), long-term
references with reordering (MR1_BT_A wrong; MR2–MR5_TANDBERG and MR6–MR8_BT refused), CVFI2_SVA_C, and the classes the hardware or VA-API do not
cover: FMO/ASO (FM*, BA3_SVA_C), SP slices (SP1, sp2).

## KI-18: GStreamer needs `GST_VA_ALL_DRIVERS=1` (v3.5.0)

**Status:** external (GStreamer's VA plugin whitelists drivers) · untested as an importing client

GStreamer's `va` plugin only registers decoders for drivers it knows; set `GST_VA_ALL_DRIVERS=1` in the environment to
use this one. The import-ahead behaviour this driver paces for (KI-16) has only been tested with Chromium; GStreamer
pipelines were tried at 1080p60 AV1 only.

---

## KI-19: 8-bit video in Firefox on Arm's proprietary Mali driver needs a helper or a Firefox patch (v3.5.0)

**Status:** external (Mozilla Bug 2078820, patch v3 submitted) · Plaid Pi ships the helper

With Arm's libmali (the usual GPU driver on vendor kernels), Firefox's import of the 8-bit chroma plane (GR88) fails with
`EGL_BAD_MATCH` and Firefox falls back to software for every 8-bit video; 10-bit imports fine. This is Firefox + the GL
driver, not this VA-API driver. Plaid Pi ships a small library on Firefox's library path that redoes that import as R16;
a Firefox patch that does the same is under review (Bug 2078820). With Mesa (Panthor) the problem does not exist. The
Firefox figures in this file were measured with that helper or patch in place.

---

## KI-22: HEVC PPS sent once per IRAP, without the stream's scaling lists — FIXED in v4.0.0

**Status:** fixed in v4.0.0 (2026-10-25) · **Severity:** was a wrong picture or a decoder stall · measured 2026-10-25

The PPS the driver rebuilds was sent once per IRAP and never carried scaling lists. A stream whose PPS changes between pictures
(initial QP, deblocking offsets, `cu_qp_delta`, tiles, transform skip), uses several PPS ids, or codes custom scaling lists
decoded wrong, and six conformance streams stalled the decoder because their slices were parsed against a PPS they did not
match (INITQP_A/B, PPS_A, SLIST_B/D, VPSSPSPPS_A: `Failed to sync surface`).

Fix: the PPS is rebuilt for every picture under the id the slices name and sent whenever it differs from the one MPP has,
and the client's scaling lists (`VAIQMatrixBufferHEVC`, raster order, the lists in effect for the picture) are written as
`scaling_list_data()` in up-right diagonal order, every list explicit with the 16x16 and 32x32 DC values; the SPS keeps
`sps_scaling_list_data_present_flag = 0`. A picture whose client sent no matrix (or one with a zero entry, which the syntax
cannot code) goes out without PPS lists, so the hardware uses the specification's default lists, not flat ones; the driver
log says so once. The same approach as the H.264 change (KI-17).

Measured (Fluster, 2026-10-25, `evidence/2026-10-25-hevc-fluster/`): JCT-VC-HEVC_V1 128/147 → 141/147 on top of KI-5, no vector
regressing, no decoder resets during the run. The remaining six are KI-5's hardware-limit and software-fail vectors.

## KI-23: Chrome/Chromium — picture frozen after a codec switch at one resolution (surface import ignored) — FIXED in v4.5.0

**Status:** fixed in v4.5.0 (2026-12-01) · **Severity:** was a frozen picture · found 2026-11-29 (Plaid Pi Plus 7.0, Orange Pi 5 Plus, Chromium 156) · v4.0.0 and every earlier version are affected

**Symptom:** YouTube can start a 4K video in VP9 and move it to AV1 partway through (on our test video, about twenty
seconds in), at the same resolution and bit depth. In Chrome and Chromium the picture then stops on the last moments of the VP9 stream, cycling through a few nearly identical
old frames, while the sound plays on and the decoder runs at full rate. A reload helps only when the video then starts
on AV1; left alone it cleared once after about 4.5 minutes, when the browser rebuilt its frame pool (by the code, at a
change of resolution; the event itself was not seen). A run that starts on AV1 is fine, and so is Firefox across the
same switch. While stuck, `/sys/kernel/debug/dma_buf/bufinfo` lists 50 buffers of 24,883,200 bytes instead of 26 (49 in
one Chrome run): 25 attached to the GPU (the ones on screen) and 25 attached to nothing.

**Root cause:** `vaCreateSurfaces` can be asked to make a surface out of a dma-buf the client already has
(`VASurfaceAttribMemoryType` = `DRM_PRIME_2` or `DRM_PRIME`, plus a `VASurfaceAttribExternalBufferDescriptor`). The
driver read only the pixel format from the attribute list, so it answered success and gave the surface a private
buffer of its own. Chromium sends exactly that request when it re-initialises a decoder and its frame pool keeps its
format (`VaapiVideoDecoder::Initialize` destroys every VA surface; `PlatformVideoFramePool::Initialize` keeps the
frames when pixel format, coded size and visible size are unchanged; `VaapiVideoDecoder::CreateSurface` then calls
`CreateVASurfaceForPixmap` for each pooled frame — with `DRM_PRIME` for a driver whose vendor string it does not
know). The AV1 decoder then decoded into 25 private buffers nobody displayed and Chromium went on compositing the 25
pooled dma-bufs with the last VP9 pictures in them. A change of resolution rebuilds the pool through the ordinary
allocate-and-export path, which always worked.

**Fix:** the import is implemented. An imported surface is the client's dma-buf: the decode copy writes the picture
into it in the client's own layout (pitch and chroma offset from the descriptor; 8-bit rows as they are, 10-bit NV15
repacked to P010 as for any surface), `vaExportSurfaceHandle` hands the same buffer back, and destroying the surface
drops only the driver's own two references. Zero-copy never applies to such a surface, and a decoder created over
imported surfaces is treated as an importer by the AV1 start window and pacing, like a decoder whose surfaces were
exported before decoding (KI-16). A request that cannot be honoured now fails instead of getting a private buffer:
a memory type other than VA, `DRM_PRIME`, `DRM_PRIME_2`; no descriptor; more than one surface from one `DRM_PRIME_2`
descriptor; a fourcc other than NV12/P010; a non-linear modifier; protected memory; planes in several objects; luma not at offset 0, two pitches, or chroma not a whole number of rows down; a
pitch narrower than the picture; a buffer too small; a `buffers[]` value that is no file descriptor; a fd that is no
dma-buf, is read-only or cannot be mapped; a call that asks for a different bit depth from the buffer's, or a descriptor that states a smaller buffer than the surface;
an attribute of the wrong value type. `vaQuerySurfaceAttributes` lists `DRM_PRIME` next to `DRM_PRIME_2`.

Two things cannot be known when the surface is created and are handled when a picture arrives. A picture taller than
the client's buffer has rows for is cropped to what fits. A picture whose bit depth differs from the buffer's is not
written: `vaEndPicture` refuses it where the client's own parameters name the depth (H.264, HEVC, VP8, VP9 by profile, AV1),
and where a stream's depth turns out different from what it announced, `vaSyncSurface` returns a decoding error and
the buffer is left as it was. (An AV1 picture refused at `vaEndPicture` is not also reported at `vaSyncSurface`.)

**Checked on a PC:** the descriptor checks, also under qemu (`tests/import-desc-test.c`, 67 cases); the whole surface
path against a stand-in for MPP with real dma-bufs, where `tests/va-import-surfaces.c` fails on 4.0.0 ("7 still show
the FIRST clip") and passes with the fix, 8- and 10-bit, and where ten deliberately broken drivers each fail it (one of them only in
the 8-bit run, where zero-copy exists).

**Checked on the board** (Orange Pi 5 Plus, Plaid Pi Plus 7.0, MPP `+pd35`, kernel 6.1.191; runs and logs in
`evidence/2026-12-01-import-surfaces/`):
- 2026-11-30, commit `9da27e5` (tested on a work branch), driver outside the system path (`LIBVA_DRIVERS_PATH`), Chromium's GPU sandbox
  off: `tests/va-import-surfaces.sh` passes with the fix and fails on 4.0.0; five VP9 to AV1 switches in Chromium 156
  gave 150 imports, none refused, the picture kept moving, the count of surface buffers went from 26 to 25 at each
  switch and never to 50, and the AV1 start window completed in 722-796 ms.
- 2026-11-30, commit `2924878` (the 4.5.0 code), GPU sandbox on: the VA test passes at 8 and 10 bits on MPP;
  across the switch every import request was honoured (Chromium 156: 25, Chrome 158: 24), none refused, at most 26
  buffers.
- 2026-12-01, the installed package (4.5.0~rc1, then 4.5.0): `tests/va-import-surfaces.sh` passes all 120 checks;
  hardware output equals ffmpeg's software decoder frame for frame on VP9 8-bit, VP9 profile 2 and HEVC Main 10;
  Chromium 156 across the switch imported 24, none refused, no driver errors; Firefox 161 and mpv decode in hardware
  as before (Firefox with two local VP9 files). Chrome 158 stayed on VP9 for 100 s in four sessions with the package,
  so its switch was checked only with `2924878`. The older regression tests
  pass on the installed 4.5.0: `tests/va-export-before-decode.c`, `tests/multi-decode.sh` (10 of 10 rounds, three
  decoders in one process, every frame bit-identical to software) and `tests/abandon-soak.sh` (10 minutes, 193 decoders
  opened and closed in one mpv process, dma-buf fds flat at 51 or fewer). With Mesa Panthor mpv keeps its first
  decoder, so the early-abandon path that test was written for was not exercised.
- 2026-12-02, the Plaid Pi Plus 7.5 release image (this package, Chrome's GPU sandbox on, no driver log): by eye, the
  maintainer watched Chrome 158's picture keep moving through the VP9 to AV1 switch. Firefox 161 played the test video's
  4K60 AV1 on the AV1 decoder (its interrupt rate was about 63 a second while it played), smooth by eye with no
  recorder running. The same day's flicker in demanding AV1 scenes is KI-16. No logs of these checks are in the
  evidence folder.

**Not checked:** a long run in a browser; a 10-bit stream switching codec in a browser (YouTube sent the test title as
8-bit in both codecs); Firefox across the YouTube switch; AV1 in the automated test (its clips are VP9 and VP8).

**On 4.0.0:** update to 4.5.0. Otherwise ending the browser's GPU process (Chrome's Task Manager, Shift+Esc, "GPU
Process", End process) clears it without closing the tab: Chrome starts a new one at once (seen once; the buffer count
went back to 26). A reload helps when the video then starts on AV1. `RKVA_HIDE_AV1=1` in the browser's environment
hides AV1 from it, which should keep YouTube on VP9 so that no switch happens (not tested).

---

## KI-24: YouTube in Chrome plays 2160p60 as VP9, not AV1, after a playback that dropped many frames (v5.0.0)

**Status:** external (YouTube's player keeps a 30-day cap in the site's local storage) · fix below, no sign-out

After a playback in which many frames dropped, YouTube's player can cap AV1 at 60 frames a second below 2160p. The
site's local storage then holds `yt-player-performance-cap` = `{"1p60":2159}` and
`yt-player-performance-cap-active-set` = `["1p60"]`, each stored with an expiry 30 days after it was set. From then on 2160p60 plays as VP9 in that browser
profile, while AV1 at 1440p60 and at 2160p30 still plays and Firefox (its own storage) keeps getting AV1 at 2160p60:
it looks like a decoder limit and is not one. Seen 2026-12-05 on an Orange Pi 5 Plus with Chrome 158: the cap was set
during a session with the 4.5.0 driver; Chrome's own record for AV1 2160p60 (the profile's `shared_proto_db`, which
`navigator.mediaCapabilities` answers from) showed only 1.6 % dropped, and removing the two keys alone brought AV1
2160p60 back. To remove them and stay signed in: on youtube.com open the console (F12; type `allow pasting` if Chrome
asks), run
`localStorage.removeItem('yt-player-performance-cap'); localStorage.removeItem('yt-player-performance-cap-active-set')`
and reload (one console line). Or wait 30 days. Heavy drops are likely to set the cap again; we saw it set during
such a session. The keys' meaning ("1" = AV1, "p60" = 60 fps, 2159 =
below 2160p) is read from their values, not from YouTube's code.

---

## KI-25: Chrome/Chromium 160 and newer need VA-API video processing to decode in hardware at all — FIXED in v5.5.0

**Status:** fixed in v5.5.0 (a video processing entrypoint, offered to Chromium, below) · v5.0.0 and every earlier
version are affected, by Chromium's code · found 2026-12-03 in Chromium's source; seen on a board 2026-12-07 (Chrome
Beta 160 with 5.0.0 decodes in software) · the fix measured with a test build 2026-12-07 and with the release's code
2026-12-16 (Chrome Beta 160 decodes 4K VP9 and AV1 in hardware; measured in Chrome, Chromium 160 was not run; details
and what was not checked below)

**What changed in Chromium:** from version 160 on, `VaapiVideoDecoder` clears every surface before the first picture
is decoded into it (commit `d9e60b9bd889`, "media/gpu/vaapi: Clear newly allocated decode VASurfaces via VPP", first in
160.0.8185.0; read here at tag 161.0.8205.1). `ClearVASurfaceWithVpp` makes a video processing context
(`VAProfileNone`, `VAEntrypointVideoProc`), fills a 16x16 NV12 surface with zeros through `vaDeriveImage`, and blits
it over the whole of every surface it allocates for its frame pool and every pooled buffer it imports again after a
decoder is re-created (KI-23's path), each followed by `vaSyncSurface`. There is no switch for it, and the only driver
excused is Chromium's own fake driver for tests. Chrome 160 is in the beta channel (the change is in its builds from
160.0.8195.6 on) and its stable release is planned for 2027-01-05 (Chromium's release schedule, read 2026-12-06).

**With a driver that has no video processing entrypoint** (5.0.0 and earlier), by that code: the context cannot be
made, the clear fails at the first surface, and the hardware decoder fails with it: the frame is not created
(allocation), or the decoder goes to its failed state with "Failed to clear VASurface with VPP" (import). Chromium's
answer to a failed hardware decoder is its software decoder. Seen on an Orange Pi 5 Plus with Chrome Beta
160.0.8195.7 and 5.0.0 (2026-12-07): the browser decodes in software, with 0 decoder interrupts and 40 % of frames
dropped at 4K60 AV1. Chrome printed neither error, not even with `--vmodule=*/media/gpu/*=4`, so do not look for that
text: the sign is that while a video plays no process holds the decoder (`sudo fuser -v /dev/mpp_service` lists
none). Every codec is affected, not only AV1. Chrome and Chromium up to 159, Firefox, mpv, FFmpeg and
GStreamer do not make this call and are not affected.

**Fix (v5.5.0):** the driver has that entrypoint. A video processing context copies a rectangle of one surface, scaled
(nearest neighbour), into a rectangle of another: NV12 and P010 in any pairing, on the CPU, finished when
`vaRenderPicture` returns. It is what Chromium's clear needs and no more:
- No deinterlacing or any other filter, no colour conversion, rotation, mirroring or blending. A pipeline that asks
  for one is refused with an error and the target is left alone; it is never run with the request dropped. The three
  capability queries say the same (no filters; NV12 and P010; 16x16 to the largest surface the driver creates).
- A context is not a decoder: it takes none of the eight decoder slots (there are 32 of its own), has no MPP instance
  and no thread.
- A cleared surface keeps its decode state, so a decoder that then gets it is treated exactly as before: the surface
  still counts as exported before its first decode, which is what the AV1 start window, pacing and write fence go by
  (KI-16).
- A buffer the client holds (exported before decoding, or imported) may still be read by the GPU: the write waits for
  those readers for at most 100 ms and then goes ahead, and says so in the log.

**Who is offered it:** only Chromium, unless `RKVA_VPP` says otherwise. The driver looks at its process's command line
when it is loaded, as it does for KI-17: `--type=gpu-process` (the GPU process) or `--utility-sub-type=media.mojom.`
(the out-of-process video decoder) is Chromium; a process whose command line cannot be read is offered the entrypoint
too. Everybody else gets the menu of 5.0.0, and libva answers the capability queries as before. `RKVA_VPP=1` (`on`,
`yes`) offers it to every client, `RKVA_VPP=0` (`off`, `no`) to none. The reason for the gate is mpv (KI-20): with the
entrypoint present and no deinterlacing filter behind it, mpv's `--deinterlace` would stop working instead of falling
back to software. A Chromium that runs its GPU code inside the browser process (`--in-process-gpu`, `--single-process`)
is not recognised: start it with `RKVA_VPP=1` (by the code; not tried). The decision is written to the driver's log
when it is loaded ("vpp: video processing offered ..."), and every blit is logged with its time.

**Checked without hardware (2026-12-06):**
- `tests/vpp-blit-test.c`, the pixel code alone: 4,178 checks (scaling up and down, both depths in every pairing,
  regions, the background colour, nothing written outside the target rectangle or the buffer, no target read back).
- The driver's own sources built into one program with stand-ins for MPP, RGA and libva (buffers in ordinary memory, no
  video or GPU device), under AddressSanitizer and UBSan: `tests/va-vpp.c` passes. It makes Chromium's calls in Chromium's
  order on both paths (allocate, export, clear; destroy, import again, clear) at five sizes and both depths and checks
  every byte of every buffer; then blits, the refusals, the queries, 32 contexts at once, two threads, and the count
  of open descriptors.
- The same program against the 5.0.0 sources fails at "VAProfileNone is not listed", and its `--expect-absent` mode
  passes there: a client that is not offered the entrypoint sees the menu 5.0.0 gave it.
- The `RKVA_VPP` rule in that program: unset and `auto` offer the entrypoint to a command line with
  `--type=gpu-process` and to a process that cannot open `/proc`, and to no other; `1` to every client; `0` to none;
  any other value is logged and treated as unset.
- Deliberately broken code fails the checks. Of 21 broken copies of the driver (a wrong chroma offset, a filter or a
  rotation accepted, a region ignored, a leaked buffer reference, the entrypoint offered to every client, and so on)
  20 fail `tests/va-vpp.c`; the other one loosens a row limit that the import check already enforces, so no VA call
  reaches it. 16 broken copies of `src/vpp.c`, that limit among them and two that only read their target back, each
  fail `tests/vpp-blit-test.c`.

**On the board with a test build of the fix** (2026-12-07, Orange Pi 5 Plus with a Plaid Pi Plus 8.0 test image, Chrome
Beta 160.0.8195.7, Chrome 158.0.8127.107 for comparison; these runs are summarised here and have no folder in
`evidence/`): with 5.0.0 the browser decodes in software (above); with the blit it decodes in hardware on both of its
buffer paths (surfaces it allocates and exports, and its own buffers imported again), VP9 and AV1, 8-bit, and 10-bit
VP9 on the export path; 403 clears in 10 runs, none refused.

- *The cost of a clear.* In the browser a 4K NV12 clear took 1.2 to 14.9 ms (median 3.7 ms on the export path, 223
  clears; 6.6 ms on the import path, 154 clears); 80 of the 377 took 10 ms or more. A 4K P010 clear took up to 30.8 ms
  (26 clears). The clears of a run (one or two decoders) took 107 to 361 ms in all, spread over each decoder's first
  pictures. Without a browser, `tests/va-vpp` pinned with `taskset` clears a 4K NV12 surface in about 1.4 ms on a big
  core (2304 MHz) and in five times that on a small one (1800 MHz); which core a browser's clear ran on was not
  recorded.
- *Start time.* The AV1 decoder's start window (its first 25 shown pictures) took 767 to 868 ms with Chrome 160 and
  the blit, 809 to 845 ms with Chrome 158 the same day (runs with and without an AV1 lead-in): no change beyond the
  spread.
- *Dropped frames.* In the hardest AV1 scenes (six minutes: a VP9 lead-in, then AV1 on the import path) Chrome 160
  with the blit dropped 309, 323 and 327 of about 22,210 frames; Chrome 158 dropped 208 and 245 with 5.0.0 and 224
  with the test build. The last clear comes about 2.5 s after the decoder starts, minutes before those scenes, and
  Chrome 158 drops as many with either driver, so the difference is put on Chrome 160 itself. That is by elimination:
  Chrome 160 cannot decode in hardware without the clears.
- *A band of an older picture* (KI-16): none in the five AV1 runs with Chrome 160. On the import path VP9 showed a
  one-flip flash in two of three Chrome 160 runs and none in four with Chrome 158 (one that day, three on
  2026-12-06): too few to call it a difference, and not counted longer. None with the release's code (below).

**The release's code** (5.5.0, 2026-12-16: built for arm64 from the release's source and loaded without installing it;
the same board with a Plaid Pi Plus 8.0 test image, stock KWin, the kernel's `vgem` module loaded at boot; 4K60, about
two minutes per run; `evidence/2026-12-16-chrome160-zerocopy/`):

| Browser | Driver | Stream, buffer path | Decode | Frames dropped | Clears |
|---|---|---|---|---|---|
| Chrome Beta 160.0.8195.19 | 5.5.0 | VP9, export | hardware | 5 of 7,507 | 15 |
| Chrome Beta 160.0.8195.19 | 5.5.0 | AV1, export | hardware | 3 of 7,515 | 26 |
| Chrome Beta 160.0.8195.19 | 5.5.0 | AV1 lead-in, then VP9 on the import path | hardware | 3 of 7,493 | 48 |
| Chrome 159.0.8154.58 | 5.5.0 | AV1, export | hardware | 0 of 7,514 | none (no video processing context, as it should be) |
| Chrome 159.0.8154.58 | 5.0.0 | AV1, export | hardware | 0 of 7,516 | — |

In the three Chrome 160 runs no clear was refused and none had to go ahead after its wait for GPU readers ran out.
Chrome logged no "Failed to clear VASurface with VPP", which says little: with 5.0.0 it did not print it either (above).
The 4K NV12 clears took 3.2 ms (VP9, export), 7.9 ms (AV1, export) and 3.5 ms (the import run) at the median, 18.2 ms
the longest. No band of an older picture (KI-16) in any of the five runs; in every run that decoded AV1 the driver's
log says the write fence found `vgem` (the VP9-only run has no fence line: the fence is for AV1 only).

`tests/va-vpp.sh` on the board: the pixel checks 4,178 passed, 0 failed; the entrypoint offered to a
`--type=gpu-process` command line and to no other, and to none with `RKVA_VPP=0`; decoding into cleared surfaces
(`tests/va-import-surfaces.sh` with `RKVA_VPP=1`) passes. Its one failing line is the count of open file descriptors,
9 before and 10 after: the extra one is MPP's syslog socket, which the test does not allow for (the same with the test
build; the script's header says so). `vainfo` for a client other than Chromium lists exactly the profiles and
entrypoints of 5.0.0.

**Not checked:**
- Chromium 160 or newer. It takes the same path as Chrome and is recognised by the same command line, but was not run.
- A Chromium started with `--in-process-gpu` or `--single-process` and `RKVA_VPP=1`, and the recognition of the
  out-of-process video decoder (`--utility-sub-type=media.mojom.`): by the code only; the runs had Chrome's GPU process.
- AV1 on the import path with the release's code (it ran with the test build, above).
- H.264 and HEVC in Chrome 160, and any size but 4K.
- 10-bit AV1, and 10-bit on the import path (10-bit VP9 on the export path ran with the test build only).
- A blit whose source or target is still being decoded or holds a zero-copy frame: Chrome clears a surface before
  the first decode into it and never earns zero-copy (KI-26). A write after the wait for GPU readers has run out.
- mpv with `--deinterlace`: not re-run; the menu it sees is the menu of 5.0.0, above.
- Arm's Mali driver and the RK3588S boards.

**Still open** (found in the code review of 5.5.0 and left for the next release; Chrome and Chromium as they run today
cannot meet them, because they blit only into whole surfaces that have had no decode yet, and sync each one):
- A blit that is refused can still touch its target. Before two of its checks (a source whose decode failed, an
  output region outside the picture) the driver gets the target ready: it waits for a decode in flight there, up to
  3 s, and if the target's picture is held with zero-copy it copies it into the surface's own buffer and gives MPP its
  buffer back, which the client may still be showing through the handle it was given. A refused pipeline should leave
  the target alone. Only a non-Chromium client offered video processing (`RKVA_VPP=1`, or a process that cannot read
  its command line) that also earns zero-copy and asks for such a blit can
  meet it. The fix: check first, then get the target ready.
- A blit on a surface an AV1 decoder is still decoding into switches off that decoder's start window and pacing: the
  blit waits for the decode the way a client's `vaSyncSurface` does, and the driver takes that for a client that
  waits for its pictures. Only a non-Chromium client offered video processing (`RKVA_VPP=1`, or a process that cannot
  read its command line) that blits from or into pictures still being
  decoded can meet it. The fix: a wait for the blit that does not count as the client's.
- `vaQuerySurfaceStatus` reports a surface ready only once a picture has been decoded into it (older than 5.5.0). A
  surface that has only had blits never reports ready, so a client that polls `vaQuerySurfaceStatus` instead of
  calling `vaSyncSurface` would wait for ever. Chrome, Chromium, FFmpeg and GStreamer call `vaSyncSurface`; only a
  non-Chromium client offered video processing (`RKVA_VPP=1`, or a process that cannot read its command line) that
  polls can meet it. The fix: ready also for a surface no decoder has used, the
  rule `vaSyncSurface` already follows.

**On 5.0.0 and earlier with Chrome or Chromium 160 or newer:** there is no setting that helps; 5.5.0 is the fix.
Firefox decodes in hardware as before; so does a Chrome or Chromium up to 159.

---

## KI-26: mpv `--vo=dmabuf-wayland` — 8-bit pictures out of order (a kept export handle and zero-copy) — FIXED in v5.5.0

**Status:** fixed in v5.5.0 (zero-copy has to be earned, below) · found and measured on hardware 2026-12-13 (v5.0.0) ·
every version from 3.5.0 to 5.0.0 has the zero-copy rule that causes it · the fix ran on a board in its second version
(2026-12-13), in its third, the rule as released (2026-12-14), and in 5.5.0 (2026-12-16; results below) · on 5.0.0
and earlier: `RKVA_ZERO_COPY=0`

**Symptom:** 8-bit video played with mpv's `--vo=dmabuf-wayland` (`--hwdec=vaapi`) shows pictures out of order: a
frame or two back, then forward again, many times a second. Measured with a 60 fps barcode clip, reading the buffer
on the display plane: 74 backward steps in 6 seconds; with `RKVA_ZERO_COPY=0` all 361 pictures in order. The same
clip through `--vo=gpu-next` is in order with zero-copy on. It is wrong on a video plane and composited by the GPU
alike. 10-bit video is not affected (it is always copied).

**Root cause:** a handle from `vaExportSurfaceHandle` is a handle to the surface, and a client may keep it. mpv's
`vo_dmabuf_wayland` does: one `wl_buffer` per `VASurfaceID`, an export only while its list holds fewer than 15 of
them (`WL_BUFFERS_WANTED`), then every later picture of a surface through the `wl_buffer` it has, starting over at a
seek or loop (`VOCTRL_RESET`) and whenever the VO is reconfigured (aspect override, rotation, crop). It never calls
`vaSyncSurface`. The driver's 8-bit zero-copy (3.5.0) hands out MPP's own buffer of ONE picture instead of the
surface's buffer, which is right only for a client that asks again for every picture. It was switched on for a
decoder as soon as one surface was exported a second time after a new decode — "the client re-exports" — and the
first pictures of `vo_dmabuf_wayland` do exactly that, because surfaces come round again before its list is full.
From then on the `wl_buffer`s made in those moments named MPP buffers that MPP kept decoding other pictures into.
The rule that turned zero-copy off again came too late: a handle that has been handed out cannot be repaired.

**Fix (v5.5.0):** the copy into the surface's own buffer is the rule, and zero-copy has to be earned.

- *What counts.* The driver numbers the pictures a client is expected to show (hidden VP9/AV1 pictures are left
  out). A picture is **taken** when the client called both `vaExportSurfaceHandle` and `vaSyncSurface` on its
  surface, in either order, after its `vaEndPicture` and before the surface is rendered into again, and did not
  read it through `vaDeriveImage` or `vaGetImage`; otherwise it is **missed**. The sync is what `va.h` asks of a
  client that reads a picture through a new handle ("This does not perform any synchronisation. If the contents of
  the surface will be read, vaSyncSurface() must be called before doing so"). Firefox, mpv's `hwdec_vaapi`
  (`--vo=gpu`, `gpu-next`), FFmpeg's DRM mapping and VLC do both for every picture. `vo_dmabuf_wayland` never syncs.
  Somebody else in its process may: mpv's screenshot of a hardware frame syncs the surface and then derives an
  image of it, and that is why a picture read through an image does not count, and costs a proof if it had counted
  already.
- *How much.* A credit: +1 per picture taken (in decoding order), at most four proofs; minus one proof per picture
  missed. A proof is 32 + S pictures (S = the surfaces the decoder uses). Zero-copy is on while the credit is at
  least one proof. The count is there for a client that keeps handles and whose exported pictures do get synced
  (none is known): between two seeks it takes at most 15 + S − 1 pictures, and it drops a decoded picture at
  every seek.

`docs/DEVELOPMENT.md`, "Zero-copy has to be earned", has the argument and its limits.

**The earlier versions and why they were not enough:** the first counted a picture as soon as it was exported and
relied on the picture mpv drops at every seek to separate one filling of the buffer list from the next. A
reconfiguration of the VO destroys the `wl_buffer`s without a seek and drops nothing: four of them a dozen pictures
apart gave 32 + S exported pictures in a row, zero-copy came on, and the bug was back (first review; 133 to 217 of
400 pictures wrong on the driver code against a stand-in for MPP). It also turned zero-copy off at the first missed
picture. The second asked for the sync as well, and counted anybody's: with mpv's `screenshot each-frame`, FFmpeg's
download synced every surface the VO had exported, and a few reconfigurations again earned it zero-copy (second
review; 8 of 9 runs wrong on the stand-in).

**On hardware** (2026-12-13, the second version, built on the board and loaded with `LIBVA_DRIVERS_PATH`, 4K60 HEVC
barcode clip):

| Client | Pictures | Zero-copy |
|---|---|---|
| mpv `--vo=dmabuf-wayland`, four aspect-override changes while playing | 361 in order | none of 900 pictures (taken 0, missed 357) |
| mpv `--vo=gpu-next` | in order | on, 774 of 846 pictures |
| a patched mpv (`vaExportSurfaceHandle` + `vaSyncSurface` for every drawn frame), with aspect changes | in order | on, 829 of 900 pictures |

Three reconfigurations gave 42 exports, and the line that announces zero-copy read `credit 47 of 43 needed`.

**The third version** (2026-12-14, the rule as released): the same picture-order test through `--vo=dmabuf-wayland`
in order with an mpv 0.42 whose `--vo=dmabuf-wayland` is as released and with the patched mpv, which keeps zero-copy
on; Firefox 162 with AV1, VP9 and H.264, zero-copy on and the picture right by eye; `tests/va-kept-handles.sh` against
real MPP: 1 failure, against 34 with 5.0.0 (the hidden VP8 frame of KI-27).

**The release's code** (5.5.0, 2026-12-16, built for arm64 from the release's source and loaded without installing
it; the same board with a Plaid Pi Plus 8.0 test image and stock KWin; the 4K60 HEVC barcode clip, composited by the
GPU, four aspect-override changes while playing, 6 s read; `evidence/2026-12-16-chrome160-zerocopy/`):

| Driver | Client | Pictures | Zero-copy |
|---|---|---|---|
| 5.0.0 | mpv 0.42.0-1~pd4 (its `--vo=dmabuf-wayland` as released), `--vo=dmabuf-wayland` | 158 steps backward, 25 torn reads | on (twice), 81 pictures held, 818 copied |
| 5.5.0 | mpv 0.42.0-1~pd4, `--vo=dmabuf-wayland` | 0 steps backward | never on, 899 pictures copied |
| 5.5.0 | the patched mpv 0.42.0-1~pd6 (exports and syncs each picture it shows), `--vo=dmabuf-wayland` | 0 steps backward | on, 824 pictures |
| 5.5.0 | mpv 0.42.0-1~pd6, `--vo=gpu-next` | 0 steps backward | on, 813 pictures |

Firefox 162 at 4K60 with 5.5.0, in hardware: AV1 with zero-copy on once 50 pictures had been taken (`credit 50 of 50
needed (18 surfaces)`), never off, no errors; the 92 pictures decoded by then were copied. It dropped 97 of 2,110
frames in about 35 s, against 89 of 2,112 with 5.0.0: one pair of runs, and the difference was not examined further.
VP9 with zero-copy on once 50 pictures had been taken (50 copied), 92 of 2,103 dropped; VP9 was not run with 5.0.0.
Chrome: zero-copy never on, every picture copied, as with 5.0.0 (the KI-25 runs). `tests/va-kept-handles.sh` against
real MPP: 48 checks pass, 1 fails, the same one as on 2026-12-14 (KI-27).

**What it costs:** a decoder's first 32 + S pictures are copied, and so is every picture it decodes before the client
has taken the last of those, since a picture counts only once the client has taken it. On the board (2026-12-16)
Firefox's AV1 decoder had 92 pictures copied before zero-copy came on and its VP9 decoder 50, with 50 needed each;
mpv, which missed two pictures at its start, had more (a missed picture starts the count again). A picture decoded
and not shown, or a screenshot, costs one proof of credit: with a full credit that is nothing, three in a row are
absorbed, a fourth turns zero-copy off for a proof's worth of pictures. By the model (S = 7) a client that drops one
frame in a hundred keeps zero-copy for practically all its pictures, one in fifty for nine in ten, one in twenty for
one in five. A seek costs more: mpv drops what it had decoded ahead, and by Firefox's code Firefox decodes from the
key frame to the seek target and drops each of those frames before exporting it, so after a seek its first 32 + S
pictures would be copied again; on the board (2026-12-14) a seek in YouTube's AV1 stream did not turn zero-copy off
in Firefox. A client that exports per picture and never syncs gets no zero-copy; none is known. A client that syncs
first and exports second (FFmpeg's DRM mapping, VLC) is copied at the sync, as in 5.0.0 (neither was run). Measured:
Firefox 162 at 4K60 AV1 dropped 97 of about 2,110 frames with 5.5.0 and 89 with 5.0.0 (2026-12-16, about 35 s, one
pair of runs, above).

**What is checked:** `tests/va-kept-handles.c` against the driver built for x86-64 with a stand-in for MPP: the
`vo_dmabuf_wayland` pattern with seeks, with reconfigurations 1 to 20 pictures apart and with a screenshot of every
picture; clients that keep handles and sync; clients that export per picture (sync after, sync before, never);
dropped pictures; a picture parked in an unused surface; a surface destroyed unexported; an occasional screenshot;
clips with hidden VP9 and VP8 frames, and a surface re-used for a hidden picture. 5.0.0 and the two earlier versions
fail it, this version passes; `tests/va-import-surfaces.c` still passes. A state-machine model of the rule over
reconfigurations, seek distances 1–200, looped clips, screenshots and 3,000 random clients: no wrong picture, and
zero-copy never on while a kept handle is in use. Compiled and linked for arm64. On hardware: the second version, the
third and the release, above; against real MPP `tests/va-kept-handles.sh` fails once with 5.5.0 (the hidden VP8 frame
of KI-27) and 34 times with 5.0.0. Not measured: Firefox's dropped frames with VP9 and H.264 against
5.0.0; Arm's Mali driver and the RK3588S boards.

**Still open:**
- A client that keeps handles **and** whose exported pictures are synced by a plain `vaSyncSurface`, with no image
  read, **and** which forgets its handles, without dropping a decoded picture, more often than every 32 + S
  pictures. No such client is known; `vo_dmabuf_wayland` would become one if it started calling `vaSyncSurface`
  and kept its buffer list keyed by surface. It would be shown wrong pictures through the handles it took while
  zero-copy was on.
- A client that takes every picture for a proof's worth of pictures and then changes its habit and keeps handles.
- A hidden VP8 frame is recognised only when the client sends the frame with its tag. Chromium does, and never
  earns zero-copy, so today this serves no client; FFmpeg cuts the header off, and a VP8 stream with hidden frames
  played through FFmpeg mostly keeps the copy.
- A picture the client takes only after 64 later pictures have been decoded does not count, as it should not; if the
  client then reads that picture through an image (`vaDeriveImage`, `vaGetImage`), it costs a proof all the same
  (found in the code review of 5.5.0, left for the next release). It errs on the safe side: zero-copy can go off a
  little early, never come on wrongly. Only a client that exports and syncs each picture, falls 64 pictures behind
  and reads old pictures through images can meet it; none is known.

The failing `vaSyncSurface` after a hidden VP8 frame, the one failure of `tests/va-kept-handles.sh` on the board, is
older than this fix and has its own entry, KI-27.

---

## KI-27: VP8 — `vaSyncSurface` fails on a surface whose last decode was a hidden frame (open)

**Status:** open · seen on the board 2026-12-14 with `tests/va-kept-handles.sh` (stage `hidden reuse`) · 5.0.0 and
5.5.0 fail it the same way · older than KI-26 and not part of it

Against real MPP, `vaSyncSurface` fails on a surface whose last decode was a VP8 frame the stream does not show
(`show_frame` = 0); MPP gives no output for a hidden VP8 frame. The test decodes the hidden frame into a surface and
then exports and syncs that surface ("hidden reuse: vaSyncSurface failed"). It is the one failure of
`tests/va-kept-handles.sh` on the board, with the third test build of KI-26 (2026-12-14) and with the release's code
(2026-12-16, `evidence/2026-12-16-chrome160-zerocopy/`); 5.0.0 fails the same stage the same way, and the same stage
passes with VP9's hidden frames. Whether a real player ever syncs such a surface was not looked at.

---

## KI-28: 10-bit pictures green and purple, squeezed to the left, with a librga that lacks the RGA3 10-bit mode — FIXED in v6.0.0

**Status:** fixed in v6.0.0 · reported in [issue #4](https://github.com/defcom5-rockchip/rockchip-vaapi/issues/4)
(10-bit AV1 at 2560x1440 in an app built on FFmpeg, with Rockchip's librga 1.10.3) · reproduced on the Orange Pi 5 Plus
2026-12-21 · 2.5.0 to 5.5.0 are affected with such a librga (2.2.0 only when built from source with librga: its release
download was built without it and always repacks on the CPU); for them `RKVA_RGA_P010=0` is the workaround

MPP decodes 10-bit video to packed NV15, and the driver repacks every 10-bit picture into P010 before a client sees it
(AGENTS.md, invariant 3). Since 2.2.0 a build with librga, and every release package from 2.5.0 on, has the RGA3 2D
engine do that repack. RGA3 writes P010 only when librga and the kernel's RGA3 driver both pass its 10-bit mode on
([airockchip/librga#45](https://github.com/airockchip/librga/issues/45)). With a librga that does not, the blit still
reports success but writes packed NV15. The client reads 10 bits per sample as 16, so the picture fills the left five
eighths (62.5 %) of the frame in green and purple and the rest stays flat green. Every 10-bit codec is affected: AV1,
HEVC Main 10 and VP9 Profile 2.

Reproduced on the Orange Pi 5 Plus (a Plaid Pi Plus 8.5 test image: 8.5 with one more Ethernet fix in its kernel,
6.1.191-vendor-rk35xx) by loading Rockchip's prebuilt librga 1.10.3 (airockchip/librga commit 31e5e71) in place of the
image's: with 5.5.0, 10-bit AV1, HEVC and VP9 test clips decoded through FFmpeg matched FFmpeg's software decoders in 0
of 60 frames on the RGA lane, and a 2560x1440 AV1 clip in 60 of 60 with `RKVA_RGA_P010=0`; in mpv the picture was the
one of the issue. The image's own librga (2.2.0+git20260725, api 1.10.6) passes the mode on: 60 of 60 with 5.5.0 and
with 6.0.0.

**Fix (6.0.0):** the RGA's output is checked against the CPU repack (the first and last row of each plane) on a
picture in one of the driver's own buffers. On a mismatch the driver logs `rga: the RGA wrote packed 10-bit, not P010 …`
in its `RK_VAAPI_LOG` log and repacks that picture, and every later 10-bit picture, on the CPU; on a match it logs that
the RGA writes P010 and keeps the RGA lane. Until the check has decided, no picture is shown from the RGA unchecked: a
picture in a buffer the client allocated and imported, and one the check cannot judge (every sample it compares is 0,
where packed and repacked rows are the same bytes), is repacked on the CPU. The driver's own buffers come from the
kernel's uncached dma-buf heap and are read without a sync call, which could wait on the driver's own write fence; on a
kernel without that heap MPP falls back to cached memory, where a stale read would most likely make the check fail (the
CPU repack takes over). With librga 1.10.3, 6.0.0 matches in 60 of 60 frames for every clip. A process
that never gets a picture the check can judge into one of the driver's own buffers (one that only imports its buffers,
or only decodes the geometries below) never decides, and repacks every 10-bit picture on the CPU: right, but slower
than 5.5.0's unchecked RGA.

6.0.0 also keeps 10-bit pictures whose width is not a multiple of 4, or whose height is odd, on the CPU: the kernel's
RGA3 driver calls them a 10-bit alignment error and logs a line for every picture (seen with 5.5.0's lane at
1998x1080 and 2558x1440 in AV1 and at 854x480 in VP9 Profile 2, whose output was still right). AV1 at 854x480 and
1366x768 never reached the RGA (MPP's AV1 stride for them is not 64-aligned), and MPP hands 854x480 HEVC over 864 wide.
Runs: `evidence/2026-12-21-rga-p010-check/`.

---

## KI-29: Odd-sized pictures lose their last chroma row; VP9 Profile 2 can crash the client at some widths — FIXED in v7.0.0

**Status:** fixed in v7.0.0 · found in a review of the picture copies, reproduced on the Orange Pi 5 Plus 2026-12-21 ·
seen with 6.0.0; earlier releases were not run · no workaround · the fixes were compared with the software decoders
sample by sample, not watched

Two faults in the code that copies a decoded picture out of MPP's buffer.

**Odd sizes.** VP8, VP9 and AV1 allow odd widths and heights. The CPU copy and repack, `vaGetImage`, `vaCreateImage` and
`vaDeriveImage` took the chroma plane of a 4:2:0 picture as floor(h/2) rows of w samples. For an odd height the last
chroma row was never written; for an odd width the last Cr sample of each row. With 6.0.0, the first frame of VP9 at
1919x1079 (8-bit and 10-bit) had its last Cb row and its last Cr row and column wrong (960 Cb and 1,499 Cr samples of a
frame); the luma was right.

**Short strides.** MPP rounds the packed 10-bit row down when it states its stride, so at some widths the stride is one
byte short of the row; 858 in AV1 and 1434 in VP9 Profile 2 are the two that were run on the board. The 10-bit copies
replaced such a stride with a wider guess and read MPP's buffer at a pitch the hardware never used: a wrong picture,
and at some widths a read past the end of the buffer. With 6.0.0 on the Orange Pi 5 Plus, the whole first frame of a
10-bit AV1 clip at 858x480 was wrong (401,516 of 411,840 luma samples), and a VP9 Profile 2 clip at 1434x806 ended the
`ffmpeg` command with a segmentation fault in 13 of 30 runs.

**Fix (7.0.0):** an odd-sized picture has ceil(h/2) chroma rows of ceil(w/2) sample pairs, in the copies and in the
image calls; where a stride or a client's buffer has no room for the extra row or sample, the copy stays at the luma
size as before. MPP's stride is used as stated, and a picture whose rows would end outside MPP's buffer is refused. The
opt-in RGA copy for 8-bit (`RKVA_RGA_COPY=1`) takes even sizes only.

With 7.0.0 on the same board: VP9 at 1919x1079 has no sample that differs from the software decoder in the three
frames compared sample by sample, 8-bit and 10-bit, and three more vectors of the VP9 conformance suite pass through
FFmpeg, all three of odd size (192 of 305; 6.0.0: 189; no vector lost). The 1434x806 clip ran to its end in 10 of 10
runs. Even sizes are unchanged in the clips compared: 4K AV1 (8-bit and 10-bit), 4K VP9 Profile 2 and 1080p HEVC
Main 10 are identical to 6.0.0 in the 120 or 121 frames compared a clip. Every odd-size result is from FFmpeg's
download of the picture; no player was run at an odd size, and VP8 was not compared (the VP8 test clips gave no frame
through FFmpeg with either driver, KI-33).

**What stays wrong (below the driver's copy, by what was measured):**
- At the short-stride widths some columns are still wrong, because the stride MPP states does not hold the row the
  hardware writes: 2 luma columns at 858x480 in 10-bit AV1 and 39 at 1434x806 in VP9 Profile 2, in the first frame of
  one run (and their chroma). At 1434x806 no frame equals the software decoder, and what the wrong columns hold
  changes from run to run. For AV1 the rounding is in MPP (`av1d_parser.c` sets the stride to width x bit depth / 8,
  rounded down and aligned to 8, and the decoder aligns it to 16); for VP9 it is concluded from the pictures and was
  not traced in MPP's source.
- AV1 at odd sizes: the last row and the last column of the picture are wrong, with 6.0.0 and with 7.0.0 (1919x1079:
  2,997 luma samples of a frame, 8-bit and 10-bit). The same copy code gives VP9 at that size without a differing
  sample, which points at what the AV1 decoder delivers and not at the copy; MPP's buffer itself was not dumped.

Runs: `evidence/2026-12-22-ticket-to-ride/`.

---

## KI-30: AV1 with order hints off does not decode — FIXED in v7.0.0

**Status:** fixed in v7.0.0 · found while reviewing the header range checks, reproduced on the Orange Pi 5 Plus
2026-12-22 · the line is in every release with AV1 (3.0.0 to 6.0.0); measured with 6.0.0 and FFmpeg · rare: libaom
writes order hints unless told otherwise

An AV1 sequence may switch order hints off (`enable_order_hint` = 0; libaom's `enable-order-hint=0`). The driver
re-serialises every frame header for MPP with GStreamer's bit writer, which sizes the frame's `order_hint` field by the
sequence's `order_hint_bits_minus_1` and expects -1 there when order hints are off. The driver passed on the value the
client gave. FFmpeg leaves it 0, so one stray bit went into every frame header and MPP rejected the stream
(`read_frame_header_obu Invalid repeated frame header OBU` in its log). By their sources, which were not run, Chromium
leaves it 0 as well, and GStreamer's VA decoder passes its parser's -1 on as 255, which the driver's copy of the field
reads as -1 again.

On the Orange Pi 5 Plus a 1080p libaom clip encoded with `enable-order-hint=0` gave 2 of 60 frames through 6.0.0 and
FFmpeg, neither of them right.

**Fix (7.0.0):** the driver sets -1 when order hints are off and leaves the field out of its sequence comparison then.
The clip decodes 60 of 60 frames, each equal to the software decoder; the same clip with order hints on is unchanged.
One clip, 8-bit, through FFmpeg. Runs: `evidence/2026-12-22-ticket-to-ride/`.

---

## KI-31: `RKVA_SYNC_POLL=1` (the polling vaSyncSurface) returns decoding errors, 3.5.0 to 6.0.0 — FIXED in v7.0.0

**Status:** fixed in v7.0.0 · found in a review, reproduced on the Orange Pi 5 Plus 2026-12-22 · 3.5.0 to 6.0.0 carry
the same line (read in each tag); measured with 6.0.0 · only with the switch set, or when the output thread could not
be started; the default path is not affected

Since 3.5.0 an output thread per decoder takes the pictures from MPP. `RKVA_SYNC_POLL=1` brings back the polling
`vaSyncSurface` of 3.0.0, and the driver falls back to it when the thread cannot be started. That branch took its 3 s
deadline from one clock (`CLOCK_MONOTONIC`) and compared it with another (`CLOCK_REALTIME`), so a call whose picture
was not ready yet gave up on its first pass and returned a decoding error.

On the Orange Pi 5 Plus with `RKVA_SYNC_POLL=1`, 150-frame 1080p clips through FFmpeg and 6.0.0: no AV1 frame came out,
H.264 lost 2 frames and HEVC and VP9 one each (FFmpeg stopped at the first error), with a `SyncSurface: TIMEOUT` line
in the driver's log for each clip; `tests/multi-decode.sh` (four decoders at once) failed 3 of 3 runs.

**Fix (7.0.0):** the deadline is compared on the clock it was taken from, and the polling loop drains only its own
decoder. The same clips give 150 of 150 frames, each equal to the software decoder, with no timeout line, and
`tests/multi-decode.sh` passes 3 of 3 runs. Runs: `evidence/2026-12-22-ticket-to-ride/`.

---

## KI-32: AV1 pictures in more tile groups than the driver's buffer table holds are refused (open)

**Status:** open · seen on the Orange Pi 5 Plus 2026-12-22 · 6.0.0, 7.0.0 and 7.5.0 behave the same · rare: it takes an
encoder told to write that many tile groups

FFmpeg hands the driver two buffers for every AV1 tile group of a picture, and the driver's table holds 256 buffers. A
1080p libaom clip with 128 tiles in 128 tile groups a frame is refused when FFmpeg creates the buffers (`Failed to
create slice data buffer … resource allocation failed`), and no frame comes out, with 6.0.0 and with 7.0.0. A clip of
the same 128 tiles in fewer tile groups (libaom was asked for 100) decodes, each of its 8 frames equal to the software
decoder, with both. Whether the hardware decoder would take more was not looked at. 7.5.0 (2026-12-23) refuses the
128-group clip the same way; the 100-group clip was not run on it. Runs: `evidence/2026-12-22-ticket-to-ride/`,
`evidence/2026-12-23-wait-for-readers/`.

---

## KI-33: VP8 through FFmpeg's VA-API decoder gives no frame (open)

**Status:** open · seen on the Orange Pi 5 Plus 2026-12-22 while testing 7.0.0 · 6.0.0, 7.0.0 and 7.5.0 behave the same; by
the source no release differs, but none older was run

Four VP8 clips from libvpx (640x480, 1280x720, 1920x1080 and one with hidden frames) gave no frame through
`ffmpeg -hwaccel vaapi`, with 6.0.0 and with 7.0.0 (MPP `+pd36`). MPP logs `vp8d_parser: decoder_frame_header err ret
-1007`, the driver `decode_put_packet failed after retries`, and FFmpeg reports `Failed to end picture decode issue: 23
(internal decoding error)`. mpv logs the same error for each frame of such a clip. FFmpeg's software decoder gives
every frame of the four clips.

FFmpeg hands a VA-API driver a VP8 frame without its frame tag (the first 3 bytes, 10 in a key frame). The driver
passes what it is given on to MPP, and MPP's parser reads a frame header from the first bytes. No release has had code
that writes the tag back. A client that sends the whole frame decodes: Chromium does, and so do the repository's test
programs, which decode VP8 on the same board (`tests/va-kept-handles.sh`, apart from KI-27, and
`tests/va-import-surfaces.sh`).

7.5.0 (2026-12-23) gave no frame either from three VP8 clips (640x480, 1280x720 and 1919x1079; the clip with hidden
frames was not run on it).

**Workaround:** play VP8 with the software decoder (`mpv --hwdec=no`). Runs: `evidence/2026-12-22-ticket-to-ride/`,
`evidence/2026-12-23-wait-for-readers/`.

---

## KI-34: mpv `--vo=dmabuf-wayland` — 10-bit pictures show two frames at once under KDE Plasma (a copy into a buffer the compositor still reads) — FIXED in v7.5.0

**Status:** fixed in v7.5.0 · seen by the maintainer on the Orange Pi 5 Plus 2026-12-22 (KDE Plasma 6.6, Mesa's Panthor
driver, 4K at 120 Hz) · 6.0.0 and 7.0.0 measured; older releases were not run · the fix measured from the picture on
screen and watched

**Symptom:** 10-bit video played with mpv's `--vo=dmabuf-wayland` flickers where the picture moves: the right side and
the bottom show a later picture than the top left, while still areas look clean. On an 81-minute VP9 Profile 2 HDR10
4K60 file, 6.0.0 flickered from the start and 7.0.0 less often, on and off; the meter below puts both in the same range.
mpv's default output (`gpu-next`) and Firefox were not affected. Chrome keeps 7.0.0's path (below); Chrome 159 showed no
mixed picture in playback apart from a few samples at the test clip's loop point in 2 of 4 runs with 7.0.0 (none in the
7 runs on the builds of the fix that leave its surfaces out; too few runs to blame either). Chromium was not run.

**Cause:** a Wayland client gets a buffer back once the compositor no longer needs it, but the compositor's last read
of it can still be running on the GPU, covered by the read fence Mesa puts on the shared buffer. The driver copies each
10-bit picture, and each 8-bit picture that is not zero-copy, from MPP's buffer into the surface's own buffer, the one
mpv exported to the compositor, and that copy never waited for the fence. The RGA lane's in-fence held nothing back
either: the BSP kernel's RGA driver honours an acquire fence only for asynchronous jobs, and the driver's blits are
synchronous.

**Fix (7.5.0):** the copy into a surface's own buffer first waits until the GPU has finished reading it, at most 40 ms
per picture, then writes anyway (with `RK_VAAPI_LOG` set, the log says `still busy ... writing anyway`, rate-limited).
The bound is per picture, not per call: with a slow compositor, calls that wait for a picture or for the decoder
(such as `vaEndPicture`, `vaSyncSurface`, `vaExportSurfaceHandle`, `vaDestroySurfaces`) can be held up, and by more than 40 ms
in one call when several pictures queue behind it. Unchanged: imported surfaces, which already waited for their
readers, and surfaces exported with `vaExportSurfaceHandle` before their first decode, which Chromium does and
GStreamer is expected to (not run). Those keep 7.0.0's copy: Chromium holds its VA lock across `vaEndPicture`, and next
to an AV1 decoder in fence mode the wait could sit behind the driver's own write fence until the bound; and a build of
the fix that also waited for Chrome's surfaces showed older pictures again in Chrome (169 and 390 steps backward in
20 s, against 0 to 3 in every other browser run). GStreamer's
Wayland output may therefore still show this. Not covered: the late copy of a held zero-copy picture, and MPP reusing
a zero-copy buffer.

**Measured** with clips that show their frame number in nine places, read from the buffer on screen about 185 times a
second (a sample is mixed when the nine numbers differ; samples the reader could not decode are left out), mpv
`--vo=dmabuf-wayland`, 20 s runs unless noted: 7.5.0's driver file from its package on 2026-12-23, 7.0.0's release
driver file on 2026-12-22 apart from the fifth VP9 run (12-23):

| 4K60 clip | 7.0.0, mixed samples | 7.5.0, mixed samples |
|---|---|---|
| VP9 Profile 2 HDR10 | 24.0 to 30.1 % in four runs (one of 30 s), 40.4 % in a fifth | 0; 0 of 14,118 in a 90 s run |
| the same, CPU repack (`RKVA_RGA_P010=0`) | 41.4 % | 0 |
| the same, `--vd-queue-enable=yes` | not run | 0 |
| HEVC Main 10 HDR10 | 18.5 % | 0 |
| AV1 10-bit HDR10 | 0.74 % | 0 |
| VP9 Profile 0, zero-copy off (`RKVA_ZERO_COPY=0`) | 0 | 0 |
| H.264 8-bit, zero-copy | 0 | 0 |

6.0.0 on the VP9 clip: 16.1 to 37.0 %. mpv dropped no frame in these runs (1 in the AV1 runs, with either driver). In a
logged 20 s 7.5.0 run, 779 of 1,682 copies waited, 5.7 ms at the median and 16.0 ms at most (30 to 48 % of the copies
waited in the logged runs); none reached the bound. mpv's default output did not wait in the logged runs of the
fix, and its own HDR pass drops about the same with every driver, within the run-to-run spread (189 of 1,200 frames in
one 7.5.0 run, 177 to 185 in three 7.0.0 runs, 179 to 193 on the builds of the fix). Firefox 162 on the builds of the
fix, and Chrome 159 on the two that leave its surfaces out: no mixed picture, about the same drops as 7.0.0. Decoded pictures did not change: 14 of the 15 test
clips that decode through FFmpeg are identical to 7.0.0's frame for frame, and the fifteenth (VP9 Profile 2 at
1434x806, KI-29) varies from run to run with either driver; four more give no frame with either driver (KI-32,
KI-33). Six Fluster suites (865 vectors) give 7.0.0's result for every vector, with the same decoder interrupt counts
over both cores.

**Watched** (the maintainer, 2026-12-23, the fix's build, which differs from 7.5.0's only in the version string): no
flicker on the 81-minute VP9 file with `--vo=dmabuf-wayland` (0 decoder and 5 output frames dropped) and with the
test image's mpv script for 4K and HDR (`--vo=dmabuf-wayland --vd-queue-enable=yes --vd-queue-max-samples=8`; 0 and
11); 7.0.0 on the
same file the day before flickered (0 and 24). Later the same day, on 7.5.0's own driver file with
`--vo=dmabuf-wayland`: no flicker.

**Not measured:** GNOME (Mutter), other compositors, Arm's Mali driver, GStreamer, Chromium.

**Workaround on 7.0.0 and older:** play 10-bit video with mpv's default output, without `--vo=dmabuf-wayland`.

Runs: `evidence/2026-12-23-wait-for-readers/`.

---

## Reporting

Open an issue with: board model, kernel (`uname -a`), distro, driver version
(`vainfo` prints it), the MPP build (`apt-cache policy librockchip-mpp1`), the codec/resolution involved, and `ffprobe` output for a
local file that reproduces it. For browser reports, `about:support` (Firefox) or
`chrome://gpu` (Chrome) plus whether `sudo fuser -v /dev/mpp_service` shows the
decoder process during playback.
