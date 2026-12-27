<p align="center">
  <img src="docs/branding/ticket-to-ride.svg" alt="Release ticket: Number Nine presents Ticket to Ride. T2R, Rockchip. rockchip-vaapi 7.5.0, hardware video decode. Admit one, 7.5.0" width="640">
</p>

# Number Nine Ticket to Ride

*Number Nine Ticket to Ride* is the name of this project, **rockchip-vaapi**. The repository and the package are still
called `rockchip-vaapi`, and the driver file is still `rockchip_drv_video.so`, so every link and install command stays
the same.

*Number Nine* is a tribute to the graphics-card maker of the 1980s and 1990s; this project is not affiliated with or
endorsed by Number Nine, the successors to its assets, or Rockchip. "Ticket to Ride", on the ticket
above, is also the name of releases 7.0.0 and 7.5.0, after Number Nine's T2R graphics chip (see the end of the AV1
section).

VA-API driver for Rockchip RK3588 / RK3588S (RK3576 untested) that bridges **libva** to
**librockchip-mpp** (MPP), enabling hardware-accelerated video decode in
applications such as Firefox.

**Original author:** Eduardo García-Mádico Portabella — EGP Sistemas (woodyst@gmail.com)
**Fork maintainer:** defcom5-rockchip, with Claude (Anthropic) as co-engineer — see [AI-assisted development](#ai-assisted-development)
**License:** LGPL-2.1-or-later (the artwork in docs/branding/ excepted)

---

## What it does

The Rockchip RK3588 SoC includes dedicated video decoders for H.264, HEVC,
VP8, VP9 and AV1. However, no vendor-supplied VA-API driver exists for them. This project fills that gap by implementing the complete
`VADriverVTable` (VA-API 1.20) and forwarding decode work to the Rockchip MPP
library, which in turn uses the hardware VPU.

Key features:

- H.264, HEVC, VP8, VP9 and AV1 hardware decode, 8- and 10-bit (AV1 since v3.0.0 "Plaid Number Nine", see below)
- Zero-copy DRM PRIME 2 surface export (NV12 and P010, DMABUF)
- Fixes for several decoders on one VA display, multi-threaded clients and players that
  abandon decoders early (Firefox's media process, ffmpeg 8, mpv) in v2.5.0 — see KI-12
- 4K60 AV1 in Firefox (v3.5.0 "Pepper SGT"): one AV1-engine job per picture with Plaid Pi's MPP `+pd32` or later (other MPP builds re-decode, [known issue KI-14](KNOWN-ISSUES.md#ki-14-av1-decoded-twice-per-early-synced-picture-without-plaid-pis-mpp-v350)), 8-bit zero-copy
  export, a per-decoder output thread instead of a 1 ms polling sync; in Chrome/Chromium no more green or old frames
  at playback start and quality switches (see below, KI-15 and KI-16)
- H.264 and HEVC parameter sets rebuilt per picture with the streams' scaling lists, H.264 field pictures and CAVLC
  multi-slice, the HEVC slice-header rewrite for SPS-level reference sets, the High 10 initial QP, and a safe AV1
  resolution change (v4.0.0 "Pepper Pro"): JVT-AVC_V1 111/135, JVT-FR-EXT 48/48 on the hardware, JCT-VC-HEVC_V1 141/147 bit-exact
- Surfaces imported from a client's dma-buf (`DRM_PRIME`, `DRM_PRIME_2`) are honoured, so Chrome and Chromium no longer
  freeze the picture at a mid-stream codec switch; a request the driver cannot honour is refused instead of getting a
  private buffer (v4.5.0 "Pepper Pro", KI-23)
- AV1: a dma-buf write fence on every buffer Chrome and Chromium import, signalled when the decoded picture has landed in it,
  so the GPU, the compositor and the display controller wait for the copy instead of showing a band of the previous
  picture in demanding AV1 scenes (v5.0.0 "Imagine 128", KI-16; measured in Chrome, Chromium takes the same path but
  was not run; needs the kernel's `vgem` module)
- Hardware decode in Chrome and Chromium 160 and newer, which clear every decode surface through VA-API video
  processing and decode in software when a driver has none: the driver offers `VAProfileNone` /
  `VAEntrypointVideoProc`, a scaled copy between NV12 and P010 surfaces with no filters, to Chromium only (v5.5.0
  "Imagine 128", KI-25; measured with Chrome Beta 160, Chromium 160 was not run)
- 8-bit zero-copy has to be earned: it comes on only for a client that exports and syncs each picture it shows, so
  mpv's `--vo=dmabuf-wayland`, which keeps its export handles, shows its pictures in order again (v5.5.0, KI-26)
- 10-bit pictures stay right with a librga or kernel that lacks the RGA3 10-bit mode (Rockchip's prebuilt librga
  1.10.3, for one): the RGA's output is checked against the CPU repack before it is trusted (v6.0.0, KI-28)
- Odd-sized VP9 pictures keep their last chroma row and the last Cr sample of each row (AV1 at odd sizes stays wrong
  below the driver's copy), a VP9 Profile 2 clip at 1434x806 no longer ends FFmpeg with a segmentation fault, AV1 with
  order hints off decodes and the polling `vaSyncSurface` works again: the fixes from a review of the buffer lifetimes,
  the picture copies and the header code (v7.0.0 "Ticket to Ride", KI-29 to KI-31)
- Each 10-bit picture, and each 8-bit one that is not zero-copy, is copied from the decoder's buffer into the buffer
  the player shows; that copy now waits, 40 ms at most per picture, until the compositor's GPU has finished reading the
  buffer, so 10-bit video through mpv's `--vo=dmabuf-wayland` no longer shows two frames at once under KDE Plasma
  (v7.5.0 "Ticket to Ride", KI-34; measured from the picture on screen and watched on an Orange Pi 5 Plus with Mesa's
  Panthor driver; surfaces a client exports before their first decode, as Chromium does, keep 7.0.0's copy; GNOME,
  Arm's Mali driver, GStreamer and Chromium not measured)
- Compatible with Firefox 128+ (VA-API PDM path, RDD process)
- Implements the full VA-API 1.20 vtable (`__vaDriverInit_1_20`)

## Supported hardware

| SoC | Board (tested) |
|-----|---------------|
| RK3588 | Orange Pi 5 Plus (7.5.0: tested on an unreleased Plaid Pi Plus 9.0 test image; 6.0.0 and 7.0.0 on a Plaid Pi Plus 8.5 test image, 8.5 with one more Ethernet fix; 5.5.0 on a Plaid Pi Plus 8.0 test image, 5.0.0 on Plaid Pi Plus 7.5, 4.5.0 on 7.0, Mesa Panthor; earlier releases: a forum tester, Armbian vendor kernel); Rock 5B (should work) |
| RK3588S | Orange Pi 5B (tested up to 4.0.0, every number in this README outside the 4.5.0, 5.0.0, 5.5.0, 6.0.0, 7.0.0 and 7.5.0 checks; 4.5.0, 5.0.0, 5.5.0, 6.0.0, 7.0.0 and 7.5.0 have not run on the 5B or with Arm's Mali driver); Orange Pi 5, Rock 5A / 5C (should work) |
| RK3576 | Untested (its decoder has AV1, but this driver's AV1 path has only run on RK3588) |
| RK356x | Untested; no AV1 decoder |
| RK3539 | Not tested by this project. Reported by Ricardo Pardini (`rpardini`) with the self-contained package (PR #5): with the 7.5.0 build Chrome decodes H.264, HEVC, VP9 and AV1 in hardware at 1080p; 4K60 drops frames on the desktop |

Kernel: a Rockchip vendor (BSP) kernel with MPP — `/dev/mpp_service` must exist. Tested on Armbian's vendor branch
(6.1.189-vendor-rk35xx; 4.5.0, 5.0.0, 5.5.0, 6.0.0, 7.0.0 and 7.5.0 on 6.1.191-vendor-rk35xx, 5.0.0 with a `vgem` module built from that
kernel's source, 5.5.0 with a Plaid Pi Plus 8.0 test image's kernel (8.0's with one Ethernet fix, which has `vgem` and loads it at boot), 6.0.0 and 7.0.0 with a Plaid Pi Plus 8.5 test image's (8.5's with one more Ethernet fix), 7.5.0 with an unreleased Plaid Pi Plus 9.0 test image's, which has `vgem` and loads it at boot); earlier releases
also on ubuntu-rockchip 6.1.0-1027. Mainline kernels (Armbian current/edge)
decode through V4L2 and have no MPP; this driver does not apply there.

## Supported codecs

This driver advertises only what has been verified to decode correctly on
hardware. Anything not listed here is deliberately **not** offered to clients,
so players and media servers fall back to paths that work (software decode,
server-side transcode) instead of rendering a broken picture.

| Codec | Profile | Status |
|-------|---------|--------|
| H.264 | Constrained Baseline, Main, High | ✅ hardware decode (B-frame routing fixed in v2.1.2, KI-1). v4.0.0: custom scaling matrices, interlaced streams, per-picture PPS changes and CAVLC multi-slice pictures fixed — JVT-AVC_V1 111/135 and JVT-FR-EXT 48/48 bit-exact (74 and 6 in 3.5.0; FR-EXT's other 21 vectors are 4:2:2, which ffmpeg decodes in software, KI-17); KI-17, KI-20, KI-21 (the last two mostly: POC type 1 and FMO/ASO/SP stay open) |
| VP8   | Version 0–3 | ✅ advertised; decodes when the client sends the whole frame (as Chromium does; shown with the repository's tests), not through FFmpeg or mpv (KI-33) |
| VP9   | Profile 0 (8-bit) | ✅ hardware decode, including non-16-aligned widths |
| H.264 | High10 | ✅ advertised since v2.1.3; v4.0.0: the two conformance vectors (FREH10-1/2) decode bit-exact through ffmpeg — scaling matrices, and the initial QP that ffmpeg hands over with the bit-depth offset added (KI-17; the Chromium/GStreamer recognition is by command line and symbols, not yet seen on a live stream). Firefox 157 and 159 decode High 10 on the hardware through this path (157 measured 2026-10-25; 159 checked by eye 2026-10-26); Chromium offers High 10 H.264 to software only |
| HEVC  | Main (8-bit) | ✅ hardware decode, advertised (v2.1.0+). v4.0.0: slices that use SPS-level reference-picture sets are rewritten with inline sets, and the PPS is rebuilt per picture with the stream's scaling lists (KI-5, KI-22) — JCT-VC-HEVC_V1 141/147 bit-exact on 2026-10-25 (17 in 3.5.0); the remaining 6 are listed in KI-5 |
| HEVC  | Main10 | ✅ hardware decode + zero-copy display, advertised since v2.1.3 (mpv and Firefox verified; see KI-3 for the history); the KI-5 and KI-22 fixes apply |
| VP9   | Profile 2 (10-bit) | ✅ hardware decode + zero-copy display, advertised since v2.1.3 |
| AV1   | Main (Profile 0), 8- and 10-bit | ✅ hardware decode since v3.0.0 "Plaid Number Nine": the driver rebuilds the OBU headers MPP needs from the VA-API parameters; matches the Fluster reference checksums on 215/242 libaom and 34/36 Chromium conformance vectors with MPP `+pd35` (213 and 31 with an older MPP: the difference is the film-grain vectors), the rest explained in KI-13. v4.0.0: a mid-stream resolution increase no longer corrupts memory — exporting players get a surface of the new size, downloading clients a clean refusal (KI-13) |

Releases before v2.0.0 advertised HEVC, High10 and VP9 Profile 2 without decoding
them correctly — see [KNOWN-ISSUES](KNOWN-ISSUES.md) for the full story.

> **Panthor / Panfrost GPU stacks (mainline Mesa):** libva auto-detects the driver from v2.1.5 (shipped `panthor_drv_video.so` / `panfrost_drv_video.so` symlinks); on older versions set `LIBVA_DRIVER_NAME=rockchip`. See KI-9.
>
> **Menu switches:** `RKVA_HIDE_10BIT=1` hides the three 10-bit profiles again if a client cannot present P010, and
> from v3.0.0 it also makes every profile 8-bit only (no P010 surfaces, a 10-bit AV1 picture is refused), because
> 8- and 10-bit AV1 share one profile. `RKVA_HIDE_AV1=1` hides AV1. Any value hides, even `0`; leave the variables
> unset to keep everything.
>
> **Browsers:** Firefox, Chrome and Chromium can all decode through this driver over VA-API; which codecs a page is
> offered also depends on the browser's own build and settings. Chromium builds that decode through libv4l-rkmpp
> (V4L2) do not use it (KI-6). On Arm's proprietary Mali GL driver, unpatched Firefox and mpv's zero-copy path draw
> 10-bit near-black — see KI-11 for the fixes.
>
> **Chrome and Chromium 160 and newer** clear every decode surface through VA-API video processing before they use
> it, and stop decoding in hardware when a driver has none: releases up to 5.0.0 have none. 5.5.0 has the entrypoint
> they ask for (`VAProfileNone` / `VAEntrypointVideoProc`: a scaled copy between surfaces, no filters, offered to
> Chromium only; `RKVA_VPP` below). Install 5.5.0 before Chrome or Chromium 160 reaches you (Chrome 160's stable
> release is planned for 2027-01-05): the same package as before, and for AV1 the same `vgem` module as for 5.0.0
> ([INSTALL.md](INSTALL.md)). A Chromium started with `--in-process-gpu` or `--single-process` is not recognised and
> needs `RKVA_VPP=1`. On an Orange Pi 5 Plus Chrome Beta 160 decodes 4K VP9 and AV1 in hardware with 5.5.0 and in
> software with 5.0.0; Chromium 160 was not run, nor H.264 or HEVC in Chrome 160 — see
> [KI-25](KNOWN-ISSUES.md#ki-25-chromechromium-160-and-newer-need-va-api-video-processing-to-decode-in-hardware-at-all--fixed-in-v550) for what is and is not verified.

### AV1

AV1 is the one codec where VA-API and MPP disagree about who parses the headers: clients hand the driver parsed
picture parameters plus the tile payloads, MPP wants a complete OBU stream. `src/av1.c` writes that stream back —
sequence header, frame header, tile-group framing — with a vendored copy of GStreamer's AV1 bit writer
(`src/av1/`, five bugs fixed and segmentation implemented, see [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)). The one value VA-API never passes, `refresh_frame_flags`, is read
from the next picture's reference map, so every picture is held until its successor arrives (or until the client
syncs it, when it is decoded at once; with Plaid Pi's patched MPP — librockchip-mpp1 `+pd32` and later, RK3588 —
MPP keeps that decode and stores it into the right slots afterwards, otherwise the slot refresh follows as a second,
hidden decode: one extra AV1-engine job per such picture, see [KI-14](KNOWN-ISSUES.md#ki-14-av1-decoded-twice-per-early-synced-picture-without-plaid-pis-mpp-v350)). Conformance measured through
`ffmpeg -hwaccel vaapi` (see `evidence/2026-10-11-av1-fluster/`); decode on the AV1 engine confirmed by interrupt
counts in Chrome, Firefox and mpv, the picture checked by eye in Chrome and Firefox.
Film grain is applied by the hardware when MPP has the one-line fix from rockchip-mpp issue #974 (Plaid Pi's MPP `+pd35`, published
2026-10-25 — https://github.com/defcom5-rockchip/mpp/releases/tag/pd35 — and the pull request we have prepared upstream); with an older MPP, grainy streams decode to the clean picture. `RKVA_AV1_NO_GRAIN=1` turns
the grain off for a decode (the player can then apply its own).
`RKVA_AV1_WRITER_DEBUG=1` prints the bit writer's warnings (`2` adds its debug trace), `RKVA_DUMP_AV1=file` saves the stream sent to MPP.
AV1 needs MPP's `av1d` and the RK3588's AV1 decoder (RK356x has none); film grain depends on MPP (#974).
Releases are named after Number Nine's graphics hardware, first its Pepper boards, co-processor graphics cards of the late
1980s — this driver's whole job is handing video work to a co-processor. 3.0.0 was "Plaid Number Nine"; 3.5.0 was
"Pepper SGT", after the board of that name (1987: a TMS34010 beside an Intel 82786, 1–4 MB, ISA); 4.0.0 and 4.5.0 were
"Pepper Pro", after the series that followed it (Pepper Pro 1024, 1280 and 1600, 1988–1990, TMS34010; the 1024 shipped
with 1.5–2 MB in ISA and MCA versions). 5.0.0, 5.5.0 and 6.0.0 are "Imagine 128", after Number Nine's card of 1994, generally
called the first 128-bit graphics card. 7.0.0 and 7.5.0 are "Ticket to Ride", after the 128-bit graphics chip (T2R) of
Number Nine's Revolution 3D card of 1997. The name is a tribute; this project is not affiliated with or endorsed by Number Nine or
the successors to its assets. The project's own name is now *Number Nine Ticket to Ride*
(see the top of this page).

## Dependencies

Runtime:
- `libva2` (>= 2.20; the driver exports only the 1.20 init entry point)
- `librockchip-mpp1` (any ≥ 1.5.0 decodes every codec, but the Ubuntu-Rockchip PPA builds lose frames in VP9 sessions
  past ~65,536 frames, KI-10; for that, and for 4K60 AV1 in Firefox and clean AV1 last frames in Chrome, KI-14/15, use
  Plaid Pi's MPP build, published for Ubuntu 24.04 and 26.04 at https://github.com/defcom5-rockchip/mpp/releases/tag/pd35)
- `librga2` (the RK3588 2D engine, used for the 10-bit conversion)
- `libva-drm2` (Chrome and Chromium load it together with `libva2` and give up on VA-API when it is missing)

The self-contained package `rockchip-vaapi-bundled` (INSTALL.md) has MPP and librga linked in and needs neither
`librockchip-mpp1` nor `librga2`.

Build:
- `libva-dev`
- `librockchip-mpp-dev`
- `librga-dev` — required by default: `make` stops if librga is missing. `make RGA=no`
  builds without it, and 10-bit is then converted on the CPU.
- `pkg-config`, `gcc`

## Quick start

```bash
# Build (needs librga-dev, or: make RGA=no) and install
make
sudo make install

# Launch Firefox with hardware decode
LIBVA_DRIVER_NAME=rockchip \
LIBVA_DRIVERS_PATH=/usr/lib/aarch64-linux-gnu/dri \
MOZ_DISABLE_RDD_SANDBOX=1 \
firefox
```

`MOZ_DISABLE_RDD_SANDBOX=1` turns off the sandbox of Firefox's media decoding process. The
Debian package sets these variables system-wide by default, for every user (its debconf question
has medium priority, so apt does not show it). To turn them off: `sudo dpkg-reconfigure
rockchip-vaapi` (`rockchip-vaapi-bundled` for the self-contained package) and answer No.

In Firefox, also enable via `about:config`:

| Preference | Value |
|-----------|-------|
| `media.hardware-video-decoding.enabled` | `true` |
| `media.ffmpeg.vaapi.enabled` | `true` |
| `media.rdd-ffmpeg.enabled` | `true` |

## Verifying hardware decode

The driver logs only when `RK_VAAPI_LOG` names a file:

```bash
RK_VAAPI_LOG=/tmp/rk-vaapi.log LIBVA_DRIVER_NAME=rockchip MOZ_DISABLE_RDD_SANDBOX=1 firefox
# play a video, then:
grep -E 'mpp_init OK|EndPicture|ExportSurfaceHandle' /tmp/rk-vaapi.log | head
```

While a video plays, the player must hold the decoder device:

```bash
sudo fuser -v /dev/mpp_service   # lists Firefox's RDD process, Chrome's GPU process, mpv, …
```

## Permanent Firefox launcher

Create `/usr/local/bin/firefox-hw`:

```bash
#!/bin/sh
export LIBVA_DRIVER_NAME=rockchip
export LIBVA_DRIVERS_PATH=/usr/lib/aarch64-linux-gnu/dri
export MOZ_DISABLE_RDD_SANDBOX=1
exec /usr/bin/firefox "$@"
```

```bash
chmod +x /usr/local/bin/firefox-hw
```

## Development

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for architecture, VA-API
internals, MPP integration details, and how to add support for new codecs.

## AI-assisted development

This fork's driver — the HEVC bitstream assembler, the AV1 path, the per-picture H.264/HEVC
parameter sets and slice rewrites, the 10-bit export lanes, the profile advertisement and the
test tooling, the write fence, the video processing entrypoint, the earned zero-copy rule, the RGA 10-bit check, the review fixes and the copy's wait for the compositor, through release 7.5.0 — was designed and implemented with **Claude**, Anthropic's
AI model: **Claude Opus 5.5**, **Claude Fable 5.2** and **Claude Fable 5.1** in the current work, Opus 5
and Fable 5 earlier, each credited per commit in the `Co-Authored-By` trailers. **defcom5-rockchip** set the
design constraints and decided what shipped; up to 5.0.0 they also reviewed the changes and ran the tests and
measurements on real hardware (for 4.5.0 and 5.0.0, scripted runs that Claude drove over SSH on the maintainer's
Orange Pi 5 Plus). For 5.5.0 Claude ran the board tests over SSH on that board and Claude review agents checked the
code, the claims, the package, the public text and the build's provenance, with a second round on the fixes; for 6.0.0
Claude ran the board tests, defcom5-rockchip watched the result on the board's screen, and four review agents checked the
code, the claims, the package and the public text, with two more on the reworked check; for 7.0.0 two review agents
read the buffer-lifetime and picture-copy code, Claude wrote the fixes and two more agents tried to break them, the
header range checks and their fuzz targets were written by Claude in separate work, Claude ran the board tests, four review
agents checked the code, the claims, the package and the public text, and two more checked the fixes that followed
(one of them found a fault in one of those fixes, which was fixed before the release). Nobody watched 7.0.0's pictures before the
release: they were compared with the software decoders and with 6.0.0 frame by frame. For 7.5.0 defcom5-rockchip saw
the flicker on the board's screen, Claude found the cause and wrote the fix, eight review agents checked it in four
rounds, Claude ran the board tests, defcom5-rockchip watched the result on the board's screen, and four review agents
checked the release and two more the reworked text; what they found in the text and the evidence tools was fixed
before the release. The tests: up to 4.0.0 the Fluster conformance suites and the release measurements on the
Orange Pi 5B (RK3588S, Arm's Mali driver, libmali g24p0), from 4.5.0 on the Orange Pi 5 Plus; the players (Firefox, Chromium, Chrome, mpv) on the 5B and, since
the Plaid Pi 6.5 image, on the Orange Pi 5 Plus (RK3588) with Mesa Panthor. Each release's
`evidence/` folder holds the runs, and separate review agents (also Claude) go over the code, the claims, the
integration and the docs before a release (five for 5.5.0, plus a second round; four for 6.0.0, plus two on the rework; four for 7.0.0, plus two on the rework; eight on 7.5.0's fix, then four on the release, plus two on the rework).

The base driver this fork started from (woodyst/rockchip-vaapi, April 2026: the VA-API vtable,
the MPP plumbing, the H.264 parameter-set reconstruction and the H.264 bit writer) was written by
Eduardo García-Mádico Portabella — EGP Sistemas with the assistance of Claude Sonnet 4.6 in about
3–4 hours across two sessions, and reviewed and tested by him on his hardware. That statement
covers the base driver only, not the fork's changes.

### Fork additions — defcom5-rockchip

This fork (`defcom5-rockchip/rockchip-vaapi`) builds on the base driver above, adding:

- **truongsinh's PR #2** (chroma-plane re-stride into the exported layout, optional RGA
  blit offload, RTFormat / surface-attribute reporting) — previously unmerged upstream.
- **VP9 unaligned-width fix** — 64-align the exported surface stride so VP9 streams whose
  coded width is not a multiple of 16 (e.g. 2970×2160@25, 1.375:1 Academy-ratio content)
  no longer render as a solid green frame. See [REPRO.md](REPRO.md).

- **AV1 decode (v3.0.0 "Plaid Number Nine")** — `src/av1.c`/`av1.h`, the `do_av1_decode` submit policy
  (refresh_frame_flags deferral, early decode on sync, synthesised show_existing, hidden KEY as INTRA_ONLY,
  film-grain surface routing), the six fixes to the vendored GStreamer AV1 bit writer in `src/av1/` and the
  `tests/av1/` harness were written by Claude (Opus 5.5 and Fable 5.1) in pair sessions; defcom5-rockchip set the
  design constraints, ran every measurement on the Orange Pi 5B and reviewed each change. Fluster results and the
  attribution table are in `evidence/2026-10-11-av1-fluster/`.
- **H.264 and HEVC conformance (v4.0.0 "Pepper Pro")** — per-picture PPS with the streams' scaling lists for both
  codecs, H.264 field pictures and CAVLC multi-slice, the High 10 initial-QP correction with client recognition, the
  HEVC slice-header rewrite with inline reference picture sets (`src/hevc.c`), and the AV1 surface growth/refusal on a
  resolution change; written by Claude (Fable 5.1) in pair sessions under the same division of work, every change
  measured on the Orange Pi 5B against Fluster and real players. Evidence in `evidence/2026-10-25-*/`.
- **Imported surfaces (v4.5.0 "Pepper Pro")** — `src/import.c`, the import path in `rk_CreateSurfaces2`, the
  bit-depth guards at `vaEndPicture` and `vaSyncSurface`, `tests/va-import-surfaces*` and `tests/import-desc-test.c`;
  written by Claude (Fable 5.2) in pair sessions under the same division of work, the release by Claude (Opus 5.5).
  Board runs on the Orange Pi 5 Plus in `evidence/2026-12-01-import-surfaces/`.
- **Write fence (v5.0.0 "Imagine 128")** — the `vgem` write fence on buffers the client holds, the sync-file path for
  buffers the GPU is still reading, and `evidence/2026-12-03-write-fence/sffence.c`; written by Claude (Fable 5.2 and
  Fable 5.1, the sync-file path and the release by Opus 5.5) in pair sessions under the same division of work. Board
  runs on the Orange Pi 5 Plus in `evidence/2026-12-03-write-fence/`.
- **Video processing and earned zero-copy (v5.5.0 "Imagine 128")** — the `VAProfileNone`/`VAEntrypointVideoProc`
  blit offered to Chromium 160 and newer (`src/vpp.c`, `tests/vpp-blit-test.c`, `tests/va-vpp*`), and the rule that a
  decoder's client earns zero-copy by exporting and syncing every picture it shows (`tests/va-kept-handles*`); written by
  Claude (Fable 5.2) in pair sessions under the same division of work, the merge and the release by Opus 5.5. Board runs
  on the Orange Pi 5 Plus in `evidence/2026-12-16-chrome160-zerocopy/`.
- **RGA 10-bit check (v6.0.0 "Imagine 128")** — the RGA's 10-bit output is checked against the CPU
  repack before it is trusted, so a librga or kernel without the RGA3 10-bit mode gets the CPU repack instead of a green picture (KI-28,
  issue #4); written by Claude (Opus 5.5) under the same division of work. Board runs on the Orange Pi 5 Plus in
  `evidence/2026-12-21-rga-p010-check/`.
- **Review fixes (v7.0.0 "Ticket to Ride")** — odd-sized pictures and MPP's short 10-bit strides in the copy lanes
  (KI-29), AV1 with order hints off (KI-30), the polling `vaSyncSurface` (KI-31), surfaces of a destroyed decoder, and
  checks on what a client hands over; with them `tests/fuzz/`, fuzz targets for the AV1, HEVC and H.264 header code;
  written by Claude (Fable 5.2); the review that found them and the board runs were Claude's too, and
  defcom5-rockchip decided what shipped. Board runs on the Orange Pi 5 Plus in `evidence/2026-12-22-ticket-to-ride/`.
- **The copy waits for the compositor (v7.5.0 "Ticket to Ride")** — the decode copy into a surface's own buffer waits,
  40 ms at most per picture, for the GPU jobs still reading it (KI-34); the flicker seen by defcom5-rockchip, the fix written by
  Claude (Opus 5.5) and measured with a meter that reads the frame numbers off the buffer on screen (in the evidence
  folder), checked by eight Claude review agents in four rounds and watched by defcom5-rockchip on the board. Board runs on the Orange Pi 5 Plus in
  `evidence/2026-12-23-wait-for-readers/`.

These fork additions were developed with the assistance of **Claude (Opus 5.5, Fable 5.2, Fable 5.1, Fable 5 and Opus 5)**.
Up to 5.0.0 they were reviewed, tested, and validated on real hardware by **defcom5-rockchip**: the **Orange Pi 5B
(RK3588S)** with Arm's Mali driver (libmali g24p0) and, earlier, panfork Mesa 23, Firefox 154 VA-API; for 4.5.0 and
5.0.0 the **Orange Pi 5 Plus (RK3588)** with Mesa Panthor, in scripted runs that Claude drove over SSH on the
maintainer's board. For 5.5.0, 6.0.0, 7.0.0 and 7.5.0 Claude drove the scripted runs on that board, Claude review agents
checked the changes, and defcom5-rockchip decided what shipped. (The base-driver validation credit
above belongs to Eduardo García-Mádico Portabella; it does not cover these fork additions.)

## License and attribution

**LGPL-2.1-or-later** — see [LICENSE](LICENSE). Per-file copyright is recorded in
[debian/copyright](debian/copyright); the driver sources carry SPDX identifiers.
The Number Nine logo and the release ticket in [docs/branding/](docs/branding/) are not under the LGPL. They are
© 2026 defcom5-rockchip, all rights reserved; they may be used unmodified to refer to this project (details in its README).

This is a fork, and the lineage matters:

- **Eduardo García-Mádico Portabella** (`woodyst`) wrote the original driver —
  the VA-API vtable, the MPP plumbing, the H.264 parameter-set reconstruction and
  the H.264 bit writer (`bs.h`) this fork still builds on. Upstream: https://github.com/woodyst/rockchip-vaapi
- **truongsinh** contributed the surface-stride fixes carried here from upstream PR #2.
- **The GStreamer project** — `gstav1bitwriter.c`/`.h` (Intel, He Junyan, 2022) and `gstav1parser.h` (Georg
  Ottinger, Intel), LGPL-2.0-or-later / LGPL-2.1-or-later, vendored in `src/av1/` from GStreamer 1.28.2 with six
  marked changes (`src/av1/README`). The AV1 path is built on them.
- **defcom5-rockchip** maintains this fork: the HEVC bitstream assembler (`src/hevc.c`,
  original work — upstream has no HEVC), the NV15 to P010 repack with its NEON path,
  B-frame and reference-routing fixes, `vaDeriveImage`, the honest profile
  advertisement, the AV1 OBU re-serialiser (`src/av1.c`, v3.0.0), the per-picture H.264/HEVC parameter sets and the
  HEVC slice-header rewrite (v4.0.0), and the test tooling. Developed with Claude as co-engineer;
  contributions are attributed in the commit trailers.

Rockchip MPP, libva and the other libraries this links against carry their own
licenses and are not redistributed here.

## Contributors

| who | what |
|---|---|
| **Eduardo García-Mádico Portabella** (`woodyst`) | original driver: VA-API ↔ MPP bridge, H.264 path, the H.264 bit writer this fork builds on |
| **TruongSinh Tran-Nguyen** (`truongsinh`) | surface-stride fixes (upstream PR #2) |
| **GStreamer project** (Intel / He Junyan, Georg Ottinger) | the AV1 bit writer and parser headers vendored in `src/av1/` |
| **defcom5-rockchip** | fork maintainer: 10-bit zero-copy (GR1616 fix), Main10/High10/VP9 P2, Chrome created-depth export, Panthor/Panfrost libva names, the RGA3 NV15→P010 export lane, AV1 (v3.0.0), the H.264/HEVC conformance work (v4.0.0), the KI test ladder, releases — and the RK3588 kernel-side fixes that surfaced along the way (Armbian `linux-rockchip` PR #548) |
| **Claude** (Anthropic) — Opus 5.5, Fable 5.2, Fable 5.1, Fable 5, Opus 5, Sonnet 4.6 | co-engineer on the fork, credited per commit in the `Co-Authored-By` trailers: root-cause work, patches, test tooling and the documentation |
| An Armbian forum tester (RK3588 Orange Pi 5 Plus / Armbian vendor kernel) | confirmed Chrome 10-bit HEVC and VP9 Profile 2 hardware playback with 2.1.5, measured the 2.2.0-rc1 RGA lane (97 → 1 dropped frames at 4K60 HDR), and reported the Panthor libva naming that became the shipped symlinks |
| **Ricardo Pardini** (`rpardini`, Armbian) | the self-contained `rockchip-vaapi-bundled` package and the workflow that builds it for Debian 13, Debian testing and Ubuntu 26.04 (PR #5), the `libva-drm2` dependency, `vgem` in Armbian's vendor kernel ([armbian/build#12093](https://github.com/armbian/build/pull/12093)), and the RK3539 report |
| **nyanmisaka** (`ffmpeg-rockchip`, `jellyfin-ffmpeg`) | the RGA3 P010 recipe (`RK_FORMAT_YCbCr_420_SP_10B` + the 10-bit flags) the export lane follows, and the Rockchip lanes in Jellyfin's FFmpeg |

## RGA export lane (10-bit)

Since 2.2.0, a build with librga does the per-frame copy into the exported surface on the
RK3588's RGA3 2D engine for 10-bit streams too: MPP's packed NV15 is converted to
true P010 in hardware (same `RK_FORMAT_YCbCr_420_SP_10B` on both sides,
`is_10b_compact = is_10b_endian = 1` on the P010 side, byte-pitch strides),
verified bit-exact against the previous CPU repack on 4K HDR10 content.
At 3840x2160 the blit takes about 3.8 ms on one RGA3 core and removes about
5 s of CPU time per 20 s of 4K60 playback from the decoding process.
`RKVA_RGA_P010=0` forces the CPU repack for 10-bit. Since 6.0.0 the RGA's 10-bit output is checked
against the CPU repack before it is trusted: a librga or kernel that does not pass the RGA3 10-bit mode on (Rockchip's
prebuilt librga 1.10.3, for one) makes the RGA write packed 10-bit, and the driver then repacks on the CPU and says so in
the `RK_VAAPI_LOG` log (KI-28). 10-bit widths that are not a multiple of 4, and odd heights, stay on the CPU: the
kernel's RGA3 driver logs an alignment error for each such picture. The 8-bit NV12 copy stays on the CPU by default (as in 2.1.5); `RKVA_RGA_COPY=1` enables it for pictures of even width and height, `RKVA_RGA_COPY=0` turns every RGA copy off for A/B tests.
Since 3.5.0 a client that takes a new handle for each picture (Firefox, mpv `hwdec=vaapi` with `--vo=gpu` or
`gpu-next`) gets 8-bit frames without any copy: the driver exports MPP's own buffer when its stride is 64-aligned and
keeps it until the surface is reused (`RKVA_ZERO_COPY=0` turns this off). Chromium, vaapi-copy and ffmpeg's download
path keep the copy. So does a client that keeps the handles it was given (mpv `--vo=dmabuf-wayland`): up to 5.0.0 it
was taken for the first kind after its first few pictures and showed pictures out of order
([KI-26](KNOWN-ISSUES.md#ki-26-mpv---vodmabuf-wayland--8-bit-pictures-out-of-order-a-kept-export-handle-and-zero-copy--fixed-in-v550)). From 5.5.0 zero-copy has to be earned: a picture counts when the client both exported
and synced it (`vaExportSurfaceHandle` and `vaSyncSurface`, in either order) before reusing its surface, and did
not read it through `vaDeriveImage` or `vaGetImage`; 32 such
pictures in a row, plus one per surface, turn zero-copy on, and each picture that does not count takes as much off
the credit again. A client that syncs a picture before it exports it (FFmpeg's DRM mapping, VLC) still gets that
picture copied at the sync, as with 5.0.0.
`RKVA_SYNC_POLL=1` brings back the 1 ms polling vaSyncSurface of 3.0.0 instead of the per-decoder output thread
(AV1 pacing, below, then polls too).
AV1 pictures go to MPP from a per-decoder thread, so vaEndPicture returns before the picture is decoded. A client that
never waits on its pictures (Chromium syncs each surface once, when it imports it) is paced instead: vaEndPicture returns
once the picture from two pictures earlier is in its surface, about what 3.0.0 had (`RKVA_PACE=n` changes the depth,
`0` turns pacing off and brings Chromium's old-picture and green flashes back). For a client that imports its surfaces
before decoding into them (Chromium, GStreamer) a new decoder — playback start, every YouTube quality step — decodes
its first 25 shown pictures before vaEndPicture returns (`RKVA_PACE_START=n`, `RKVA_PACE_START_MS=n` adds a time floor),
which removed the green/old-frame flicker 3.0.0 showed there (none seen in 10 measured first plays, with Plaid Pi's MPP); with Plaid Pi's MPP
every later shown picture is decoded at once too, so the last frame of a stream is right (KI-15). The remaining case,
Chromium compositing a buffer whose copy is still running in a demanding scene (a band of the previous picture, KI-16),
is closed in 5.0.0 by a dma-buf write fence: before an AV1 picture goes to MPP the driver attaches a `vgem` fence to the
buffer the picture will land in and signals it when the copy is done, so the GPU, the compositor and the display
controller wait for the picture on their side (`RKVA_FENCE`, on wherever a `vgem` render node exists; `off` restores
4.5.0's picture path). Only AV1 pictures and only buffers the client holds are fenced, and only while the decoder's
output thread runs (`RKVA_SYNC_POLL=1` turns the fence off); clients that wait on their pictures (Firefox, mpv, FFmpeg)
and the other codecs keep the 4.5.0 path, except that a picture whose surface was destroyed in flight is dropped (see
the 5.0.0 changelog) and, from 7.5.0, the copy into a surface's own buffer waits for the compositor, except for
surfaces exported before their first decode (KI-34). 5.0.0 also gave the RGA copies an in-fence for the GPU's read fences on their destination; it never
held a copy back, because the BSP kernel's RGA driver honours an in-fence only for asynchronous jobs and these blits
are synchronous (found in 7.5.0).

### Environment switches

All default to the tested behaviour; set one only to diagnose a problem. Any value counts as "set", including `0`,
unless a value is listed.

| Variable | Default | Effect | When to use |
|---|---|---|---|
| `RK_VAAPI_LOG=file` | off | per-call log with timings; "deferred refresh available" shows the patched MPP is in use | any report |
| `RKVA_HIDE_10BIT` | off | hide the 10-bit profiles | a client that cannot present P010 |
| `RKVA_HIDE_AV1` | off | hide AV1 | an AV1 problem you want to route around |
| `RKVA_ZERO_COPY=0` | on for a client seen to export and sync every picture | 8-bit frames are always copied into the surface instead of exporting MPP's buffer; any other value is the default, there is no value that forces zero-copy | a client that shows a stale 8-bit picture, or pictures out of order (KI-26) |
| `RKVA_SYNC_POLL=1` | off | the 1 ms polling vaSyncSurface of 3.0.0 instead of the output thread; also turns the write fence off (the polling returned decoding errors from 3.5.0 to 6.0.0, KI-31) | to compare with 3.0.0 |
| `RKVA_PACE=n` (0–7) | 2 | AV1 pacing depth for clients that never wait on a picture; `0` = off | Chromium old-picture/green flashes |
| `RKVA_PACE_START=n` (0–64, or `all`) | 25 | shown pictures a new decoder decodes before vaEndPicture returns; `all` = every picture | start/switch flicker vs dropped frames |
| `RKVA_PACE_START_MS=n` (≤ 10000) | 0 | the start window also lasts at least this long | slow starts |
| `RKVA_FENCE=auto`/`off` | auto | AV1: a dma-buf write fence on each buffer the client holds (Chrome/Chromium import theirs), signalled when the picture has landed, so GPU and compositor wait for the copy; needs the kernel's `vgem` module loaded before the browser starts (`modprobe vgem`); unset or empty, `auto`, `vgem`, `1`, `on`, `yes` = on; `off`, `0`, `no` = the 4.5.0 behaviour (anything else is logged and means off) | AV1 flicker in demanding scenes (KI-16) |
| `RKVA_VPP=auto`/`1`/`0` | auto | the video processing entrypoint (`VAProfileNone` / `VideoProc`: a scaled copy between NV12/P010 surfaces, no filters), which Chrome/Chromium 160 and newer need to decode in hardware (KI-25; from 5.5.0, measured with Chrome Beta 160): unset or `auto` = offered to Chromium only (recognised by its command line when the driver is loaded) and to a process that cannot read its own command line; `1`, `on`, `yes` = offered to every client; `0`, `off`, `no` = to none, the menu of 5.0.0 (anything else is logged and means `auto`) | `1`: a Chromium the driver does not recognise (`--in-process-gpu`), or a client of your own. Not for mpv: its `vavpp` deinterlacer would start and pass interlaced frames through (KI-20) |
| `RKVA_AV1_NO_DEFER` | off | never use MPP's deferred refresh (always re-decode) | to compare with other MPP builds |
| `RKVA_RGA_P010=0` / `RKVA_RGA_COPY=1` | RGA for 10-bit, CPU for 8-bit | choose the copy engine | RGA problems |
| `RKVA_AV1_WRITER_DEBUG=1`/`2`, `RKVA_DUMP_AV1=file` | off | AV1 bit-writer warnings / dump the stream sent to MPP | AV1 stream problems |
| `RKVA_DUMP_H264=file`, `RKVA_DUMP_HEVC=file` | off | dump the H.264 / HEVC stream sent to MPP (our headers, the client's slices) | H.264/HEVC stream problems |
| `RKVA_H264_INITQP=coded`/`ffmpeg` | recognised: Chromium and GStreamer = coded, others = ffmpeg | whether the client hands over High 10 `pic_init_qp` with the bit-depth offset added (KI-17) | a High 10 picture slightly off in a client the guess gets wrong |

All of this needs the driver to be built against librga. The v2.2.0 release download was
built without it (it does not link `librga.so.2`), so on that build 10-bit always used the
CPU repack. From v2.5.0 the build stops when librga is missing unless `RGA=no` is given,
and the package depends on `librga2`.

