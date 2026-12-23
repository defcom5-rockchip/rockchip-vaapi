# Developer documentation — rockchip-vaapi

> **defcom5 fork status.** This file began as upstream's design document, and the
> architecture it describes still holds. The fork has since added sections of its own
> (the AV1 pipeline, imported surfaces, the write fence, video processing and earned
> zero-copy, up to v5.5.0). The table (written 2026-10-11, v3.0.0) lists where upstream's
> text moved on — read [KNOWN-ISSUES.md](../KNOWN-ISSUES.md) and
> [AGENTS.md](../AGENTS.md) for the current, hardware-verified state:
>
> | upstream text below says | the fork today |
> |---|---|
> | `num_ref_idx_l0/l1_default` hardcoded to 0 ("may require this to match the stream") | **Was KI-1.** Learned from override-free slices and re-emitted; fixed in v2.1.2 (`h264_peek_ref_override`). |
> | HEVC/VP9/AV1 paths are stubs | HEVC has a real VPS/SPS/PPS assembler (`src/hevc.c`), Main and Main10 advertised, bit-exact; VP9 P0/P2 decode; AV1 since v3.0.0 through an OBU re-serialiser (`src/av1.c` + `src/av1/`), see "AV1 decode pipeline". |
> | export = NV12 as R8 + GR88 | 8-bit unchanged; 10-bit exports true P010 (NV15 repacked) as R16 + GR1616 or one composed P010 layer. Fourccs are built with `RK_FOURCC()` after the "GR16" typo that was KI-3. |
> | 64 surfaces / 8 contexts | 128 surfaces (Chrome's per-frame pool at 4K); the DRM IOMMU's 4 GB I/O space bounds it (KI-7). |
> | `vaDeriveImage` not mentioned | Implemented (aliases the surface buffer, `borrowed` flag); copy-back clients work. |
> | `priv_buf` in "system dma-heap" | Allocated with `MPP_BUFFER_TYPE_DRM` (Rockchip GEM through the DRM IOMMU); still not CMA. |
> | Firefox-only story | Firefox, mpv, GStreamer and VA-API Chromium builds. The `+rkmpp` Chromium builds do not use this driver at all (KI-6). |
>
> Lesson recorded in AGENTS.md: upstream's *Known limitations* list below named the
> B-frame reference-count bug in April 2026; it cost this fork days to rediscover in
> September. Read the limitations section of an inherited driver first.


**Author:** Eduardo García-Mádico Portabella — EGP Sistemas
**Contact:** woodyst@gmail.com

---

## Project overview

`rockchip-vaapi` is a VA-API 1.20 driver (`rockchip_drv_video.so`) that
bridges the `libva` API to the Rockchip MPP (Media Process Platform) library.
It was written from scratch because no open VA-API driver exists for the
Rockchip RK3588 SoC.

### Why a VA-API driver and not GStreamer or V4L2?

- **GStreamer**: Firefox 128+ has no GStreamer media backend. The code path
  (`dom/media/platforms/gstreamer/`) was removed; only the VA-API PDM remains.
- **V4L2**: Rockchip exposes a V4L2 interface, but it uses virtual M2M devices
  that are incompatible with Firefox's V4L2 backend (which expects real
  `V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE` M2M).
- **VA-API**: Firefox uses `libva` for hardware decode on Linux via its
  VA-API Platform Decode Module (PDM), running inside the RDD (Remote Data
  Decoder) sandboxed process.

---

## Source tree

```
rockchip-vaapi/
├── src/
│   ├── rockchip_drv_video.c   # Main driver: full VA-API vtable
│   ├── import.c / import.h    # Imported surfaces: reading and checking the client's dma-buf description
│   ├── vpp.c / vpp.h          # Video processing: the pixel work of one blit (scaled copy, NV12/P010)
│   ├── h264.c                 # H.264 SPS/PPS Annex B reconstruction
│   ├── h264.h
│   ├── hevc.c / hevc.h        # HEVC VPS/SPS/PPS reconstruction
│   ├── av1.c / av1.h          # AV1: VA parameters -> sequence/frame header OBUs
│   ├── av1/                   # vendored GStreamer AV1 bit writer + GLib-free shim
│   └── bs.h                   # Header-only Exp-Golomb bitstream writer
├── tests/                     # board tests (va-*.c/.sh, multi-decode, abandon-soak) and no-hardware unit tests
├── tests/av1/                 # raw-MPP harness, header dumper, Fluster + attribution scripts
├── evidence/                  # measured runs quoted by the docs
├── debian/                    # Debian packaging metadata
├── docs/
│   └── DEVELOPMENT.md         # This file
├── Makefile
├── README.md
└── INSTALL.md
```

---

## Architecture

```
Firefox (RDD process)
    │
    │  VA-API calls (libva 1.20)
    ▼
rockchip_drv_video.so          ← this driver
    │
    │  MppApi calls (librockchip-mpp1)
    ▼
Rockchip MPP
    │
    │  kernel ioctl
    ▼
RK3588 VPU (hardware)
    │
    │  DMA-BUF fd (PRIME 2)
    ▼
Firefox compositor (zero-copy NV12)
```

### Object model

The driver maintains five ID-namespaced flat arrays in a single `RKDriver`
heap allocation (`ctx->pDriverData`):

| Array | Max | ID base | Struct |
|-------|-----|---------|--------|
| `configs` | 16 | `0x01000000` | `RKConfig` |
| `contexts` | 8 | `0x02000000` | `RKContext` (a decoder) |
| `surfaces` | 128 | `0x03000000` | `RKSurface` |
| `buffers` | 256 | `0x04000000` | `RKBuffer` |
| `vpp` | 32 | `0x05000000` | `RKVpp` (a video processing context: no decoder behind it) |

---

## VA-API vtable (`VADriverVTable`)

The entry point `__vaDriverInit_1_20` fills all 50+ function pointers. The
functions that actually do meaningful work are:

| Function | Role |
|----------|------|
| `rk_CreateConfig` | Validate profile/entrypoint; allocate `RKConfig` |
| `rk_CreateContext` | `mpp_create` + `mpp_init`; allocate `RKContext` |
| `rk_CreateSurfaces2` | Allocate `RKSurface` slots; surface dimensions stored |
| `rk_CreateBuffer` | `malloc` + copy caller data into `RKBuffer` |
| `rk_BeginPicture` | Store render target in `RKContext` |
| `rk_RenderPicture` | Collect buffer IDs into `pending[]` |
| `rk_EndPicture` | Dispatch to `do_h264_decode()` (or future codec dispatch) |
| `rk_QuerySurfaceAttrs` | Report NV12 + `DRM_PRIME_2` support (critical for Firefox) |
| `rk_ExportSurfaceHandle` | Return `VADRMPRIMESurfaceDescriptor` with `dup()`'d DMABUF fd |
| `rk_SyncSurface` | Wait on `surface->cond` until `decoded == true` |
| `rk_Terminate` | Destroy MPP contexts; close fds; `free(RKDriver)` |

All other vtable slots are filled with stubs that return `VA_STATUS_SUCCESS`
(or `VA_STATUS_ERROR_UNIMPLEMENTED` where appropriate) to satisfy libva's
initialization checks.

---

## H.264 decode pipeline

### The SPS/PPS problem

VA-API decouples parameter parsing from decoding. Firefox (via FFmpeg) parses
the H.264 bitstream and extracts the SPS and PPS as C structs
(`VAPictureParameterBufferH264`, `VAIQMatrixBufferH264`), then passes them via
`vaRenderPicture`. It does **not** pass the original binary NALUs.

MPP's `decode_put_packet` requires a complete Annex B bitstream including SPS
and PPS NALUs prepended before each IDR slice. The driver must therefore
**reconstruct** the binary SPS/PPS from the parsed structs before each IDR
frame.

### SPS/PPS reconstruction (`h264.c`)

`h264_write_sps()` and `h264_write_pps()` encode the structs back to binary
using Exp-Golomb coding:

1. A `BSWriter` (from `bs.h`) writes individual fields as `u(n)`, `ue(v)` or
   `se(v)` elements into a temporary `raw[]` buffer.
2. The NAL header byte is written first (`0x67` for SPS, `0x68` for PPS).
3. High-profile SPS includes `chroma_format_idc` and bit-depth fields.
4. `emulation_prevent()` scans the raw bytes and inserts `0x03` bytes before
   any `0x000001` or `0x000002` sequences (required by the H.264 spec).
5. A 4-byte Annex B start code (`00 00 00 01`) is prepended to the output.

### Slice dispatch (`do_h264_decode`)

For each `EndPicture` call the driver:

1. Finds the `VAPictureParameterBufferH264` and all `VASliceDataBuffer` blobs
   in `pending[]`.
2. On IDR frames (detected via `nal_ref_idc` / slice type), prepends SPS+PPS.
3. Prepends `00 00 00 01` start codes to each slice NALU.
4. Packs everything into a single MPP packet; encodes the target surface ID
   as the packet `pts` (used to route the decoded frame back to the right
   surface).
5. Calls `mpi->decode_put_packet`.
6. Polls `mpi->decode_get_frame` in a loop; matches the output frame by `pts`
   to find the target surface.
7. Stores the `MppFrame` in `surface->frame`, `dup()`s the DMABUF fd into
   `surface->prime_fd`, then signals `surface->cond`.

---

## DRM PRIME 2 surface export

Firefox calls `vaExportSurfaceHandle` with
`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` to get a zero-copy handle to the
decoded frame's GPU memory.

`rk_ExportSurfaceHandle` returns a `VADRMPRIMESurfaceDescriptor`:

```c
desc->fourcc    = VA_FOURCC_NV12;
desc->width     = surface->width;
desc->height    = surface->height;
desc->num_layers = 2;
// Layer 0: Y plane
desc->layers[0].drm_format = DRM_FORMAT_R8;
desc->layers[0].object_index[0] = 0;
desc->layers[0].offset[0] = 0;
desc->layers[0].pitch[0]  = hstride;
// Layer 1: UV plane
desc->layers[1].drm_format = DRM_FORMAT_GR88;
desc->layers[1].object_index[0] = 0;
desc->layers[1].offset[0] = hstride * vstride;
desc->layers[1].pitch[0]  = hstride;
// Object (shared DMABUF)
desc->objects[0].fd             = dup(surface->prime_fd);
desc->objects[0].size           = hstride * vstride * 3 / 2;
desc->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
```

The `dup()` is essential: Firefox closes the fd when done; the driver keeps the
original alive in `surface->prime_fd` (tied to `surface->frame`).

### Why `vaQuerySurfaceAttributes` matters

This is the function Firefox calls **before** attempting hardware decode to
check whether the driver supports DRM PRIME 2. If it returns 0 attributes
or omits `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`, Firefox silently falls back
to software decode. The driver must return:

```c
// Pixel format
attrs[0].type  = VASurfaceAttribPixelFormat;
attrs[0].value.value.i = VA_FOURCC_NV12;
// Memory type: both VA and DRM PRIME 2
attrs[1].type  = VASurfaceAttribMemoryType;
attrs[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA
                       | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
// Max dimensions
attrs[2].type  = VASurfaceAttribMaxWidth;
attrs[2].value.value.i = 7680;
attrs[3].type  = VASurfaceAttribMaxHeight;
attrs[3].value.value.i = 4320;
```

### Imported surfaces: the same thing the other way round

`vaCreateSurfaces` can also be handed a dma-buf the client already owns: `VASurfaceAttribMemoryType` set to
`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` (a `VADRMPRIMESurfaceDescriptor`) or `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME`
(a `VASurfaceAttribExternalBuffers`), with the descriptor in `VASurfaceAttribExternalBufferDescriptor`. The surface
must then **be** that buffer. Chromium does this when it re-initialises a decoder without a change of frame format: it
keeps its frame pool and imports every pooled dma-buf as a new surface. Up to 4.0.0 the driver ignored both attributes,
returned success and decoded into a private buffer; the client showed its own, stale buffer (KI-23).

How it is done (`rk_CreateSurfaces2`, `surface_import`, `src/import.c`):

- `src/import.c` reads either descriptor into pitch, chroma offset and stated size and decides whether the decode copy
  can write that layout. Pure functions, no fd and no MPP, tested by `tests/import-desc-test.c` on any machine.
- `surface_import` takes two references of its own on the buffer — `prime_fd` (a dup) and an MPP import as `priv_buf`
  (MPP dups the fd again and maps it) — and never keeps or closes the client's fd. It refuses a fd that is no dma-buf,
  is read-only (MPP would map it read-only and the copy would fault), cannot be mapped, or is smaller than the picture
  needs; the real size comes from `lseek(fd, 0, SEEK_END)`.
- `hstride`/`vstride` are the client's (pitch in samples, chroma offset / pitch), so `rk_copy_into_surface`, which
  re-strides every picture into the surface's own layout anyway, writes straight into the client's buffer — 8-bit and
  the NV15 -> P010 repack alike, RGA when the pitch suits it. `imp_rows` crops a picture taller than the buffer has
  chroma rows for. The CPU write is bracketed with `DMA_BUF_IOCTL_SYNC`.
- `imported` switches zero-copy and `surface_grow` off for the surface; `pre_exported` is set, which is what makes
  BeginPicture classify the decoder as an importer for the AV1 start window and pacing.
- Anything that cannot be honoured returns a VA error: never a private buffer in place of the client's.
- Two things are not known at creation. A picture taller than the buffer is cropped (`imp_rows`). A picture of the
  other bit depth is never written into the client's buffer: `vaEndPicture` refuses it where the client's parameters
  name the depth (`picture_is_10bit`, and the AV1 check in `do_av1_decode_locked`, which also looks at the film-grain
  display surface); if the stream turns out other than announced the copy refuses, the surface is marked
  `decode_failed` and `vaSyncSurface` returns `VA_STATUS_ERROR_DECODING_ERROR`. The surface keeps the size and depth
  it was created with.
- The import needs an MPP whose allocators import a dma-buf by duplicating the fd and map it on demand; the dma-heap
  and DRM allocators of MPP 1.5.0 (`a8b19653`) both do.

Checks: `tests/import-desc-test.c` (no hardware) and `tests/va-import-surfaces.c` / `.sh` (on the board: decode into
client dma-bufs, re-create a decoder of another codec over the same buffers, the Chromium sequence over the driver's
own exports, the crop and depth guards, reads without a sync, teardown with pictures pending, the refusals with a
count of open descriptors). AV1 is not in the automated test; the YouTube VP9 to AV1 switch in Chromium is its check.

### Video processing: the blit Chromium 160 clears its surfaces with

Written after 5.0.0 (2026-12-06) and released in 5.5.0 after board runs with Chrome Beta 160: KI-25 lists what has
and has not been checked.

From version 160 on, Chromium clears every surface it allocates or imports for a decoder before the first picture goes
into it (`VaapiVideoDecoder::ClearVASurfaceWithVpp`, commit `d9e60b9bd889`). What it asks of the driver, in order:

1. At start-up, before its sandbox: `VAProfileNone` in `vaQueryConfigProfiles`, `VAEntrypointVideoProc` as its
   entrypoint, `VA_RT_FORMAT_YUV420` among its RT formats, a config, and surface attributes with a size and formats.
2. Per decoder: `vaCreateConfig(VAProfileNone, VideoProc)` and `vaCreateContext` with a 0x0 picture size and no
   surfaces; a 16x16 `VA_RT_FORMAT_YUV420` surface filled with zeros through `vaDeriveImage` (it must come back as
   NV12), then `vaSyncSurface`.
3. Per surface: one `VAProcPipelineParameterBuffer` (created once with no data, mapped and rewritten for every blit:
   the 16x16 surface as source, the target's whole size as output region, both colour standards `None`, an opaque
   black background, default scaling, no filters), `vaBeginPicture(target)`, `vaRenderPicture`, `vaEndPicture`,
   `vaSyncSurface(target)`. On the allocation path the surface has just been exported; on the import path it is a
   pooled dma-buf imported a moment before (the KI-23 path). If any call fails the decoder fails.

Chromium calls none of the `vaQueryVideoProc*` functions. The source is Y = Cb = Cr = 0: the point is memory that
holds nothing old, not a black picture.

How it is done (`vpp_*` in `rockchip_drv_video.c`, pixels in `src/vpp.c`):

- **A context of its own kind.** `rk_CreateContext` on a VideoProc config claims an `RKVpp` slot (id base
  `0x05000000`) instead of an `RKContext`: no `mpp_create`, no threads, none of the eight decoder slots.
  `rk_BeginPicture`, `rk_RenderPicture`, `rk_EndPicture` and `rk_DestroyContext` look the id up as an `RKVpp` first
  and hand over to `vpp_begin`, `vpp_render`, `vpp_end`, `vpp_destroy`.
- **The blit runs in `vaRenderPicture`**, once per pipeline buffer and in order, and is finished when the call
  returns. `vaEndPicture` and `vaSyncSurface` have nothing left to wait for. The pipeline buffer is copied before it
  is read (the client rewrites it; a shorter struct from an older libva reads as zeros beyond its end).
- **What it does:** a rectangle of the source, scaled with nearest neighbour, into a rectangle of the target; NV12
  and P010 in any pairing (8-bit goes into the high byte of the P010 word, 10-bit gives its high byte); the picture
  outside the output region gets the background colour when the pipeline names an opaque one, for the first blit of
  a picture only. `src/vpp.h` states the sample mapping exactly, and `tests/vpp-blit-test.c` holds it to that.
- **Where the pixels are.** On the board a surface's buffer is uncached (write-combined) memory, by the sources: the
  driver's own buffers come from MPP's default heap, which is `system-uncached` on these kernels (the decoder's own
  frames are in the cached one, which is why the decode copy reads fast), and a client's buffer usually comes from
  the GPU driver. Rows written to such a mapping go out at full speed; every read from it goes to memory. So
  `scale_plane` only writes the target, a whole row at a time, and reads each source row it uses once, in one piece.
  A row that is needed again is kept in ordinary memory: Chromium's 16x16 clear of a 2160-row picture builds 16 rows
  and writes 2160. `tests/vpp-blit-test.c` fails a blit that reads its destination back, which no other check here
  would notice. On the board `tests/va-vpp`, pinned to one core, clears a 4K NV12 surface in about 1.4 ms on a big
  core and in five times that on a small one; in Chrome Beta 160 (the test build and the release's code) 4K NV12
  clears took 1.2 to 18.2 ms and 4K P010 clears up to 30.8 ms; which core each ran on was not recorded (KI-25).
- **What it refuses,** each with its status and without touching the target: filters (`UNSUPPORTED_FILTER`);
  rotation, mirroring, blending, additional outputs and a conversion between two colour standards or ranges
  (`UNIMPLEMENTED`); a region that is empty or leaves the picture, and the target as its own source
  (`INVALID_PARAMETER`); a missing surface; a buffer that is no pipeline; calls out of order. A request is never run
  with part of it dropped. The three capability queries (libva's `vtable_vpp`) answer the same: no filters, NV12 and
  P010, 16x16 to the largest surface the driver creates.
- **The target's decode state is left alone:** `gen`, `ctx_id`, `decoded` and `pre_exported` do not change. A surface
  Chromium exported and then cleared is still "exported before its first decode" when the decoder gets it, which is
  what makes the context an importer for the AV1 start window, pacing and the write fence; and `vaSyncSurface` on a
  cleared surface returns at once instead of waiting for a decode that was never started.
- **Surfaces in use:** a decode still in flight on the source or the target is waited for first (`rk_sync_wait`), and
  a frame MPP still holds for either (zero-copy) is copied into the surface's own buffer, which is what a blit reads
  and writes. Each buffer is held with `mpp_buffer_inc_ref` for the blit, read under its surface's lock; two surface
  locks are never held together and none while pixels move.
- **Buffers the client holds** (imported, or exported before decoding) may be read by the GPU while the blit writes.
  The write waits for the buffer's fences with `poll(POLLOUT)` for at most 100 ms (`VPP_READER_MS`) and then goes
  ahead, logging that it did: Chromium holds its VA lock across the call, so an unbounded wait could hold up every
  decoder of the process. `DMA_BUF_IOCTL_SYNC` START is not called for the write (on arm64 it only waits, without a
  bound); END is, for an imported target, as for the decode copy. An imported source is read between a bounded
  `poll(POLLIN)` and START/END for reading.
- **Who is offered it.** `vpp_offered()`: the client is recognised once, in `__vaDriverInit`, by its command line
  (`--type=gpu-process`, `--utility-sub-type=media.mojom.`: the two markers `h264_client_adds_qp_bd_offset` uses),
  because Chromium's sandbox closes `/proc` afterwards; a process that cannot read its command line at all is
  offered it too (libva may unload the driver after Chromium's start-up probe and load it again inside the
  sandbox). `RKVA_VPP=1` offers it to every client, `0` to none. Where it is not offered, `VAProfileNone` is an
  unsupported profile and `vtable_vpp` is left as libva made it: the driver behaves as 5.0.0 did. The gate exists
  because of mpv: its `vavpp` filter starts as soon as a driver has the entrypoint, finds no deinterlacing filter,
  and passes interlaced frames through, where today mpv falls back to software `bwdif` (KI-20). An entrypoint for
  everybody needs a deinterlacing filter first.

Checks: `tests/vpp-blit-test.c` (the pixel code, no hardware) and `tests/va-vpp.c` / `.sh` on the board: the menu,
Chromium's sequence on the allocation and import paths with every byte of every buffer checked, blits against the
rule in `vpp.h`, the refusals, the queries, many contexts next to eight decoders, two threads, the count of open
descriptors, the `RKVA_VPP` variants, and `tests/va-import-surfaces.sh` with the clear in its pool stage (decoding
into cleared surfaces). A Chrome or Chromium of version 160 or newer playing a video is the check that counts.

**Blits and the zero-copy evidence (KI-26).** A blit gives the zero-copy rule no evidence: it does not count as
reading its source through an image (`zc_image_locked`), nor as rendering into its target again (`zc_verdict_locked`).
Today that is exact, not a shortcut: video processing is offered to Chromium only (`vpp_offered`), and Chromium
exports each surface once, when its pool is made, so it never earns zero-copy. Before video processing is offered
to any other client, `vpp_settle()` must report both: the source like `vaDeriveImage`, the target as a surface
rendered into again.

### Zero-copy has to be earned (KI-26)

With zero-copy an exported handle is MPP's buffer of **one** picture, not the surface's storage: when the client
renders into the surface again the driver releases the frame, and MPP decodes whatever comes next into that buffer.
`vaExportSurfaceHandle` promises a handle to the *surface*, so this is right only for a client that takes a new
handle for every picture it shows. What clients do, read from their sources (2026-12-13):

| Client | Export | Its own `vaSyncSurface` | Zero-copy |
|---|---|---|---|
| Firefox 157 (`FFmpegVideoDecoder::GetVAAPISurfaceDescriptor`) | every frame the decoder puts out | right after the export | yes |
| mpv 0.42 `hwdec_vaapi` (`mapper_map`; `vo=gpu`, `gpu-next`) | every frame it renders | right after the export | yes |
| FFmpeg `vaapi_map_to_drm_esh` (a hwmap to DRM PRIME) | every frame mapped | before the export | earns it, but each frame is copied at the sync, as in 5.0.0 (`surface_zc_materialize`) |
| VLC 4 (`tc_vaegl_update`) | every new picture | before the export | the same |
| mpv 0.42 `vo_dmabuf_wayland` | only while its list holds fewer than 15 `wl_buffer`s (`WL_BUFFERS_WANTED`), then one per surface it has none for; all destroyed at a seek or loop (`VOCTRL_RESET`) and at a reconfiguration (`reconfig()`). On the board: 42 exports for three reconfigurations | never by itself. But mpv's `screenshot` of a hardware frame is FFmpeg's download: `vaSyncSurface`, then `vaDeriveImage`, on the surface on screen | must never get it |
| FFmpeg `vaapi_map_frame` (hwdownload, mpv `vaapi-copy`) | never | every frame, then `vaDeriveImage`/`vaGetImage` | never |
| Chromium 160 (`ExportVASurfaceAsNativePixmapDmaBufUnwrapped`), GStreamer `va` | once per surface, when the pool is made (Chromium syncs first; GStreamer syncs only when a buffer is mapped for the CPU) | — | never |

Not looked at: Kodi. No client was found that exports for every picture and never syncs; one would stay on the copy.

Up to 5.0.0 a decoder went zero-copy as soon as one surface was exported a second time after a new decode. The first
pictures of `vo_dmabuf_wayland` (up to 15) do that (its surfaces come round again before it holds 15 handles), and the
`wl_buffer`s it made from then on named MPP buffers: pictures out of order (KI-26). A handle that has been handed out
cannot be repaired, so for a client that keeps handles zero-copy must never come on, not even for a while.

**The evidence** (`zc_track`, `zc_evidence_locked`, `zc_verdict_locked`; the picture's number and what was done
with it in `RKSurface.zc_num`, `zc_ev`):

- The pictures a client is expected to show are numbered in decoding order where they enter the decode queue. Left
  out: hidden VP9 and AV1 pictures (a client shows them, if at all, without another decode), the second field of an
  H.264 pair, and a hidden VP8 frame where the client sends the frame with its tag (Chromium: the slice parameters'
  `slice_data_offset` is 3 or 10; FFmpeg cuts the header off, VA-API's VP8 parameters do not carry the bit, and
  such a frame counts as shown; so today this reading serves no client that gets zero-copy, since Chromium never
  earns it). With AV1 film grain the picture is the one on the display surface.
- A numbered picture is **taken** when the client has called both `vaExportSurfaceHandle` and `vaSyncSurface` on
  its surface, in either order, after its `vaEndPicture` and before the surface is rendered into again. The wait
  inside `vaExportSurfaceHandle` is the driver's own and is no evidence. `va.h` on the export: "This does not
  perform any synchronisation. If the contents of the surface will be read, vaSyncSurface() must be called before
  doing so." A client that takes a new handle per picture and follows that does both, every time; a client that
  keeps handles exports only when it has none, and mpv's VO never syncs.
- A picture read through an image (`vaDeriveImage`, `vaGetImage`; `zc_image_locked`, `ZC_EV_IMAGE`) is never taken:
  it reached the client through the surface's own buffer. If it had been taken already, it costs a proof, like a
  missed one. This is for the sync that is not the VO's: with mpv's `screenshot each-frame`, FFmpeg's download
  synced every surface `vo_dmabuf_wayland` had exported, and four reconfigurations then earned that VO zero-copy
  (second review; reproduced on the driver code against a stand-in for MPP). A client that takes a handle per
  picture and makes a screenshot now and then pays one proof for each, which a full credit covers.
- It is **missed** when the surface is rendered into again (`vaBeginPicture`, the film-grain display surface) or
  destroyed first, or when 64 later pictures (`ZC_WINDOW`) were numbered first.
- Verdicts are counted in picture order: a picture that was taken waits (a bit in `zc_seen`) until every earlier
  picture has its verdict. So the count follows decoding order whatever order the client shows its pictures in, and
  a picture parked in a surface that is never used again cannot hide: it ages out as missed.

**The rule** (`zc_count_locked`, `zc_miss_locked`; state in `RKContext.zc_*` under `RKDriver.zc_lock`): a credit.
+1 for each picture taken, up to `ZC_CREDIT_CAP` = 4 proofs; minus one proof for each picture missed, not below 0.
A proof is `ZC_PROOF + zc_nsurf` = 32 + S pictures (S = surfaces the decoder has put numbered pictures into).
Zero-copy is on while the credit is at least one proof. From nothing that takes a proof's worth of pictures in a
row; a client with two proofs or more keeps zero-copy through a picture it decodes and does not show, and three
missed in a row are absorbed from a full credit. It is switched on only for a decoder whose frames can be kept
(8-bit, stride a multiple of 64: `RKContext.zc_fit`), so a 10-bit decoder's log never says "zero-copy on".

**Why both.** The sync, with the rule for images, separates every client in the table: `vo_dmabuf_wayland` takes
no picture, with or without screenshots, and its credit stays 0 or next to it. The count is for a client that keeps
handles and nevertheless gets the pictures it exports synced without an image being read; none is known. Take such
a client, keeping a handle per surface once it holds F = 15 and forgetting them all at a reset.

1. Between two resets it takes at most F + S − 1 pictures: F until it holds F handles, then one for each surface it
   holds no handle for, and at least one surface has one by then.
2. If the reset is a seek, mpv has at least one decoded picture it has not shown (`get_req_frames()` in
   `player/video.c` wants two decoded frames before it queues one), and that picture is never exported: a missed
   verdict that lies, in decoding order, between the pictures shown before the seek and those shown after it.
3. Pictures decoded after that dropped one and still shown before the seek precede it in display order: B pictures
   of its group. No encoder in use puts more than 16 between two anchors (x264 and x265 stop at 16).

So between two missed pictures it takes at most 16 + (F + S − 1) = 30 + S, two short of a proof, and each missed
picture takes a credit below one proof back to 0: its credit never reaches a proof. (In a state-machine model, seek
distances 1–200 and several pool shapes: never above 15.)

**What that leaves open.**

- **A client that keeps handles and syncs what it exports, without reading an image.** Point 2 needs a seek. A
  reconfiguration of the VO (mpv: aspect override, rotation, crop) forgets the handles and drops nothing, and so
  does a loop at the end of a file. Such a client, resetting that way more often than every 32 + S pictures, takes
  every picture, earns zero-copy and is then shown wrong pictures through the handles it took while it was on.
  This is how the first version of this fix failed with the real `vo_dmabuf_wayland` (it counted exports alone;
  four presses of the aspect key a dozen pictures apart were enough), and how the second failed with that VO plus
  `screenshot each-frame` (the screenshot's sync). The sync and the image rule close both; for a client whose
  kept pictures are synced by a plain `vaSyncSurface` and nothing else, the driver has nothing left to tell it by.
  No such client is known.
- A client that takes every picture for a proof's worth of pictures and then changes its habit is not covered
  either. The credit even delays the switch back to copying, to its fourth missed picture; the handles it took are
  wrong from its first kept one in any case.
- A client that keeps handles and syncs every picture it shows, as `va.h` asks, gives itself away after its first
  fill: its kept pictures are "synced but not exported", which no client that takes a handle per picture ever
  produces. The driver counts those as missed like any other and does nothing more with the sign.
- A client whose exports trail its decoding by 64 pictures or more never gets zero-copy (every picture ages out).
- A client that exports per picture and never syncs never gets it.

**What it costs.** The first 32 + S pictures of every decoder are copied. After that a picture decoded and not
shown — a frame `gpu-next` drops, the pictures before an H.264 recovery point, a screenshot — costs one proof of
credit, which a client with a full credit does not notice. A seek costs more. mpv drops the frames it had decoded
ahead. Firefox decodes from the key frame to the seek target and drops every frame before the target without
exporting it (`MaybeDropFrame` in `FFmpegVideoDecoder.cpp`, current mozilla-central): each is a missed picture, so
four or more of them empty the credit and the first 32 + S pictures after a seek are copied again. Share of pictures decoded with zero-copy on,
for random drops and S = 7 (model): 0.5 % dropped, all; 1 %, all; 2 %, 0.90; 5 %, 0.20; 10 %, 0.02. With "off at the
first missed picture", which the first version had: 0.82, 0.68, 0.45, 0.13, 0.02.

**Switching.** On: pictures decoded from then on are held instead of copied; a handle the client took earlier names
the surface's own buffer, which keeps its old picture. Off: frames already held stay held until their surface is
rendered into again, so a handle exported for them stays valid; later pictures are copied. Neither direction touches
a buffer a handle names.

**Log lines** (`RK_VAAPI_LOG`):

- `zero-copy: context 0x…: credit C of N needed (S surfaces), every picture exported and synced: zero-copy on`.
  C is at least N and often a little more: pictures that were held back by an earlier one are counted together
  (on the board: `credit 47 of 43 needed (11 surfaces)`).
- `zero-copy: context 0x…: picture N (surface 0x…) was exported but not synced before its surface was rendered into
  again: credit A -> B of N needed, pictures are copied` — also `synced but not exported`, `neither exported nor
  synced`, `read through an image of the surface`, `exported and synced, but then read through an image of the
  surface (vaDeriveImage or vaGetImage)`; `before its surface was destroyed`, `while 64 later pictures were
  decoded`; and at the end `zero-copy stays on` or `zero-copy off`. A decoder's first missed picture is always logged, later ones only when zero-copy
  was on or credit was lost, so a client that takes nothing gives one line, not one per picture.
- With `vo_dmabuf_wayland`: one line for the first missed picture (on the board: `picture 4 … was neither exported
  nor synced … credit 0 -> 0 of 41 needed, pictures are copied`), and never `zero-copy on`.

Checks: `tests/va-kept-handles.c` / `.sh` (on the board, or on a PC against a stand-in for MPP), stage by stage in
its header: the `vo_dmabuf_wayland` pattern with seeks, with reconfigurations and with a screenshot of every
picture, clients that keep handles and sync (the pictures they export, or every picture they show), clients that
export per picture with the sync after, before or never, dropped pictures and earning zero-copy back, a picture
parked in an unused surface, a surface destroyed unexported, an occasional screenshot, hidden VP9 and VP8 frames,
and a surface re-used for a hidden picture.

On hardware (2026-12-13, the second version of this code, 4K60 HEVC barcode clip): mpv `--vo=dmabuf-wayland` with
four aspect-override changes, 361 pictures in order, none of 900 pictures zero-copy; `--vo=gpu-next` in order,
774 of 846 pictures zero-copy; a patched mpv that exports and syncs every drawn frame, with aspect changes, in
order, 829 of 900. The third version, with the rule for images, and the release's code of 5.5.0 ran on the board too
(KI-26): the same tests in order, Firefox 162 earning zero-copy once 32 + S pictures had been taken (with 5.5.0: 50, 18
surfaces), and `tests/va-kept-handles.sh` against real MPP with one failure, a surface whose last decode was a hidden
VP8 frame (`vaSyncSurface` fails, KI-27); 5.0.0 fails that check too, among 34.
`tests/va-import-surfaces.c`, stage "no sync", turns zero-copy on (40 pictures synced and exported) before it reads
an imported surface without a sync.

---

## Memory model and the CMA constraint (4K)

There are two distinct pools of memory in play, and confusing them leads to
chasing the wrong bug:

| Buffer | Allocated by | Backing memory | Must be contiguous? |
|--------|--------------|----------------|---------------------|
| Per-surface output buffer (`priv_buf`) | this driver, in `CreateSurfaces` via `mpp_buffer_group_get_internal(MPP_BUFFER_TYPE_DRM)` | **system** dma-heap (not CMA) | no |
| MPP decode DPB (reference + work frames) | MPP internally | **CMA** (the VPU does DMA into it) | **yes** |
| GPU compositor textures | Mali / Mesa in Firefox | **CMA** | **yes** |

The driver copies each decoded frame out of MPP's DPB buffer into the surface's
own `priv_buf` (in `assign_mpp_frame`) so that MPP can immediately recycle its
small internal pool — see *Per-surface output buffers* below. Because `priv_buf`
lives in system memory, the driver is **not** a significant CMA consumer; you
can allocate hundreds of MB of surfaces without touching CMA.

The CMA pressure comes entirely from **MPP's DPB + the GPU compositor**, which
share the single kernel CMA region (`cma=` on the kernel command line, default
256 MB on most RK3588 images). A 4K NV12 frame is ~12.5 MB; VP9 keeps ~10
references, so the DPB alone is ~125–200 MB. Add the GPU's 4K compositing
buffers and 256 MB is not enough.

**Symptom of CMA exhaustion (important — it does not look like a driver bug):**
the 4K context acknowledges `info_change`, decodes 70–80 frames cleanly
(`copied=1` — or `zero-copy fd=` from 3.5.0 — no `TIMEOUT`, no VA error), then Firefox reports
`NS_ERROR_DOM_MEDIA_FATAL_ERR` with **no driver-side error at all**. MPP cannot
surface a failed contiguous allocation through the libva API, so from the
driver's point of view every call succeeded. The standalone `va_barcode_test`
decodes the same 4K stream fine because it does no GPU compositing and therefore
never contends for CMA.

**Fix:** raise CMA to `cma=512M` (or more) on the kernel command line. This is a
platform/deployment setting, not a driver change. See `INSTALL.md`.

Contrast this with AV1, which is a genuine *parse* failure: AV1 never
acknowledges `info_change` and decodes zero frames, because VA-API hands MPP
headerless tile data instead of a full OBU bitstream. CMA exhaustion is the
opposite — decode works, then a resource runs out. ***Fork: that was the
behaviour before v3.0.0; AV1 decodes now — the headers are rebuilt in `src/av1.c`.***

### Per-surface output buffers

Each `RKSurface` owns a permanent `priv_buf` allocated in `CreateSurfaces` and
kept for the surface's lifetime (its `prime_fd` never changes). `assign_mpp_frame`
copies MPP's decoded pixels into it using MPP's *real* hor/ver strides
(e.g. 3840×2176 for 4K — note the 2176 ver-stride padding) and then releases the
MPP frame immediately. This avoids two earlier bugs:

**Since 3.5.0 (8-bit zero-copy):** for a client that exports each surface again after
decoding into it (Firefox, mpv `hwdec=vaapi` under `vo=gpu`/`gpu-next`; how the driver
tells is "Zero-copy has to be earned" above), an 8-bit NV12 frame whose MPP stride is
64-aligned is *not* copied: the surface keeps the MppFrame (`zc_frame`) and
ExportSurfaceHandle hands out MPP's buffer with MPP's strides. That is safe now
because the driver holds a reference on the frame until the client renders into the
surface again (BeginPicture) — MPP cannot reuse a buffer while it is referenced — which
is exactly what the aliasing bug below lacked. Readers of `priv_buf` (Chromium imports
each surface once; vaDeriveImage/vaGetImage; a sync without an export; a writable
export) get the copy at the moment they read (`surface_zc_materialize`). 10-bit is
always copied (NV15 is repacked to P010). `RKVA_ZERO_COPY=0` restores the copy
everywhere. **Since 4.0.0:** `priv_buf` and its strides can change once after creation —
`surface_grow`, when an AV1 picture larger than the surface arrives for a client that
exports decoded surfaces afresh each frame (never for a surface exported before its first
decode); the copy in `assign_mpp_frame` therefore reads buffer and strides under the surface
lock and holds a reference on the buffer while it copies (KI-13). Measured on 4K60 AV1 in Firefox: the copy was 2.6 ms of every frame on the
decode thread.

- **Buffer aliasing ("saltando frames")**: MPP's internal display pool is only
  ~3 buffers for 4K; exporting MPP's fd directly meant MPP overwrote a buffer the
  compositor was still showing. Copying into a dedicated per-surface buffer fixes
  this.
- **Stale altref export**: VP9 altref (hidden, `show_frame=0`) frames are decoded
  by MPP as references but **not** output via `decode_get_frame` in this
  environment. The driver therefore does **not** poll/block for them (blocking
  per altref accumulated latency until Firefox's pipeline underran); it sends the
  altref to MPP, marks the surface decoded immediately, and lets the permanent
  `priv_buf` keep `ExportSurfaceHandle` valid.

## `bs.h` — Exp-Golomb bitstream writer

A header-only, zero-dependency, inline bitstream writer:

```c
BSWriter bs;
bs_init(&bs, buf, buf_size);

bs_write(&bs, value, n_bits);   // write n_bits of value
bs_write1(&bs, bit);            // write single bit
bs_write_ue(&bs, val);          // write unsigned Exp-Golomb (ue(v))
bs_write_se(&bs, val);          // write signed Exp-Golomb (se(v))
bs_rbsp_trailing(&bs);          // write RBSP trailing bits (1 + zeros to byte boundary)
size_t n = bs_bytes(&bs);       // number of bytes written
```

Exp-Golomb encoding for `ue(v)`:

```
val++ → find bit length k of val → write k zeros → write val in k+1 bits
```

---

## AV1 decode pipeline (v3.0.0)

MPP's `av1d` parses every header itself and wants a low-overhead OBU stream: the sequence header once, then one
`OBU_FRAME` per picture (frame header + tile group), `obu_has_size_field` set, no temporal delimiters. VA-API clients
deliver `VADecPictureParameterBufferAV1` plus one `VASliceParameterBufferAV1` element per tile and the tile bytes.
`src/av1.c` maps the VA structures onto the structs of GStreamer's `gstav1bitwriter.c` (vendored in `src/av1/`,
LGPL-2.0-or-later, with a GLib-free shim) and writes the OBUs; `do_av1_decode()` in the main file owns the policy.

What the VA parameters do not say, and how it is handled:

- **`refresh_frame_flags`** is absent. The successor picture's `ref_frame_map[]` shows which slots the previous picture
  took, so each picture is held until the next one arrives. If the client syncs the held picture first (Firefox and
  FFmpeg's download path do, every frame — measured: 1.47 av1d jobs per picture in Firefox at 4K60 with 3.0.0), it is
  decoded at once with mask 0 — correct picture, nothing refreshed. **With an MPP that speaks protocol 2 of the
  deferred refresh** (Plaid Pi's librockchip-mpp1 `+pd32` and later, RK3588 only; `mpp_av1d_rkva_enable()` on each
  AV1 decoder) that early decode carries an `'H'` padding OBU and MPP keeps the picture with its slot state; when the
  successor arrives a `'C'` padding OBU (mask + the hold's token) stores it into the slots — no second decode. With
  any other MPP the picture is re-submitted with the real mask later **as a hidden frame**, so the second decode
  never produces an output (the two decodes are not always identical and shared the surface).
  `RKVA_AV1_NO_DEFER=1` forces the re-decode. A shown KEY frame refreshes everything and is never held.
- **Clients that never wait.** Packets reach MPP from the per-context submit thread, so EndPicture returns before the
  picture is decoded; mpv, Firefox and FFmpeg with a download wait on each picture (vaSyncSurface, or an export after
  decoding) and never notice. FFmpeg with `-hwaccel_output_format vaapi` and no download never waits and is paced, at
  no measured cost (about 77 fps at 4K either way). Chromium syncs a surface only when it imports it (before its first decode) and then composites the
  dma-buf whenever the picture is due, so when it decodes ahead (start, seek, loop) it showed the surface's previous
  picture, or green on a surface's first use (3.5.0~rc1, caught by eye in a blind A/B and by a frame checker that
  compares every presented frame with 3.0.0's). Until a context's client has waited on a picture it rendered, and
  again after 32 pictures without such a wait, EndPicture waits until the picture from `RKVA_PACE` (default 2)
  pictures earlier is in its surface. The wait holds no driver lock and uses a monotonic cap of 150 ms (1500 ms for a
  decoder's first 4 pictures, which include MPP's info change; Chromium holds its process-wide VA lock across
  vaEndPicture; measured waits at 4K60: mean 12-14 ms, max 62 ms playing, 91 ms around seeks, first output up to
  133 ms after mpp_init). It ends early when the surface is re-targeted or destroyed or the decoder destroyed, and in poll mode (`RKVA_SYNC_POLL=1`, or no output thread) drains MPP itself. AV1 only: the other codecs
  still feed MPP from EndPicture, which blocks on MPP's input queue as in 3.0.0 (MPP runs with IMMEDIATE_OUT, so
  H.264/HEVC come out in decode order).
  **Start window:** waiting for the picture two back leaves a new decoder's first pictures unguarded, and Chromium
  shows its first picture at once and keeps playing through a YouTube rung switch (a new decoder) while a new 4K
  decoder is slow for its first pictures (first output 44-133 ms after mpp_init, every surface and copy a first
  touch, temporal units with four hidden pictures before the shown one). Green frames at every start and switch on
  3.0.0 and 3.5.0~rc2 (seen by eye in Chrome 155 and Chromium 154 on YouTube; the start/switch frame checker: MSE 1080p ->
  4K, every presented frame from the first against a software-decode reference; and a root read-only scanout
  checker that samples the composited framebuffer every vblank on first plays of the BBB film). So a paced context's
  first `RKVA_PACE_START` (25) shown pictures are decoded at once (a held picture forced early: 'H' with a capable MPP,
  a later re-decode otherwise) and EndPicture waits for each until it is decoded (3 s limit only: a 300 ms cap had fired
  on a new 4K decoder's first picture in 1 of 7 launches and showed green). 3 pictures guarded the start, the switch
  needed 12, and on screen 12 still left a stale frame right after the film's fade-in (Chromium still catching up):
  screen glitches per first play, 30 s, 3 launches each: 12 -> 3/0/1, 25 -> 0/0/0. `RKVA_PACE_START_MS` adds a time
  floor (default 0; 12 + 2 s also gave 0/0/0). Cost: about 240 ms of EndPicture time per 1080p decoder start and
  700-830 ms per 4K one (decoding that happens anyway, now in EndPicture); Chromium film drops after the start are
  unchanged (0.22 % against rc2's 0.74 % in one 60 s run each). A client that waits ends the window at its first wait.
  Hidden pictures are never forced: shown early their header differs, MPP cannot hold them and decodes them twice
  (forcing them cost half of Chromium's frames at 4K); a temporal unit has exactly one shown frame, so the shown
  picture after a hidden one resolves it in the same EndPicture, and a later show_existing_frame (no VA call in
  Chromium or FFmpeg) finds it decoded. Waiting for every shown picture (`RKVA_PACE_START=all`) closes the remaining
  mid-stream case (KI-16) but drops 17-22 % of 4K60 frames in Chromium (self-wait ~30 ms per picture). After the window, with a capable MPP, every shown picture of a paced context is still forced early (no
  wait): one MPP job per picture as for Firefox, and the newest picture is never held (KI-15 fixed there). Both apply
  only to an importer: a client that exported a surface before the context first decoded into it (Chromium's import
  at pool creation, GStreamer). mpv waits on its pictures but only after running a dozen pictures ahead; without the
  gate every mpv start waited in EndPicture for the window (53 -> 50 plays a minute in the fast-abandon test).
- **Hidden frames** (`show_frame = 0`): clients never send `show_existing_frame` to a VA driver, but they do read the
  hidden picture's surface when the stream shows it later. The driver follows a hidden picture with a synthesised
  `show_existing_frame` of one slot it refreshed; a hidden **KEY** frame instead gets a second decode of the same
  tiles as a shown `INTRA_ONLY` frame with refresh 0, because `show_existing` of a KEY makes the decoder refresh
  every slot and reset state. A hidden picture synced early is decoded as shown (INTRA_ONLY if it was a KEY).
- **Film grain:** with `apply_grain` the client renders into `current_frame` (reused between pictures) and reads
  `current_display_picture`. With MPP's #974 fix (`+pd35`) the hardware applies the grain on its post-processor output,
  which is the picture the driver keys on the display surface; the reconstruct surface is only marked decoded (the
  references stay grain-free inside MPP). Without the fix the display surface gets the clean picture.
- **Derived header fields:** tile log2 counts from the client's tile counts (uniform case) or the SB-aligned starts
  (non-uniform), skip-mode frames from the slots' order hints, `PrevGmParams` from the saved global motion of the
  primary reference, segmentation `update_data` passed through, loop restoration `lr_unit_shift`/`lr_uv_shift` as
  final spec values (what FFmpeg and Chromium pass).
- **Sequence header:** derived from the first picture (max size = that picture); `enable_superres` and
  `separate_uv_delta_q` are set so the per-frame bits can be expressed; a picture that no longer matches starts a new
  sequence header (MPP info change).
- **Refused** (`av1_frame_from_va` / `av1_seq_from_va` return -1): Profile 1/2, 12-bit, monochrome, super-resolution,
  large-scale tile, switch frames, an INTRA_ONLY frame with refresh 0xff, more than 64 tile columns or rows. A picture
  whose tile count does not match its header, or whose slice buffers are malformed, is refused at EndPicture; every
  refusal marks the picture's surfaces decoded so a waiting vaSyncSurface returns at once.

Changes to the vendored writer, each marked `rockchip-vaapi fix (n)` in the source: (1) segmentation params implemented (upstream had a TODO);
(2) loop-filter delta updates; (3) `PrevGmParams` taken from the struct address instead of `.gm_params`; (4)
`UsesChromaLr` only for Cr; (5) `lr_unit_shift` for 64x64 superblocks written as one bit; (6) `_av1_write_uniform()`
success treated as failure, so non-uniform tiles could never be written. Upstream GStreamer candidates.

Tools in `tests/av1/`: `av1mpp.c` (raw MPP decode of an IVF, the attribution reference), `fhdump.c` (every frame
header field, builds against gstreamer-codecparsers), `obulist.py`, `addtd.py` (temporal delimiters so dav1d/ffmpeg
accept a dumped stream), `obu2ivf.py`, `fhmatch.py`, `fluster-run.sh`, `attrib.sh` (driver vs raw MPP vs dav1d per
failed vector). Switches: `RKVA_DUMP_AV1=file` appends the stream sent to MPP; `RKVA_AV1_WRITER_DEBUG=1|2`; `RKVA_AV1_NO_GRAIN=1`
strips `apply_grain` from the written header (experiment switch; no visible effect on RK3588, where MPP applies none).

---

### The write fence (5.0.0)

The AV1 pacing above bounds how far the decoder runs ahead, but on the import path (KI-23) Chromium samples its own
buffer whenever it composites, and the output thread's copy into that buffer runs after `vaEndPicture` returned; in a
heavy 4K60 scene the newest picture was unfinished at hand-out for half the pictures (p99 50-66 ms), and the browser
showed the lower part of the previous picture (KI-16). `fence_attach` (see the "write fence" block in
`rockchip_drv_video.c`) closes this without a browser change: before the picture goes to MPP it attaches a `vgem` write
fence to the buffer the picture lands in (`p->out_surface`: the display surface with film grain, the render target
otherwise), for every surface whose buffer the client holds (`imported` or `pre_exported`); `assign_mpp_frame` signals it
after the copy, if it is still the fence of that picture. Rules worth knowing before touching it: vgem attaches a WRITE
fence only while nothing is pending on the buffer (-EBUSY otherwise), so a fenced copy must not wait on the buffer
(`DMA_BUF_IOCTL_SYNC START` would wait on our own fence, and so would an RGA in-fence on a kernel that honoured one for
synchronous jobs); on -EBUSY (GPU jobs still reading the
buffer's previous picture) `fence_attach_sf` snapshots those readers (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`), attaches the
vgem fence as a READ fence (allowed while only readers are pending), and exports everything and imports it back as
WRITE fences (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`), and that picture's copy waits on the snapshot only (`RKSurface.vg_snap1`,
handed to the output thread under the surface lock): those readers predate the fence, so none waits on it (through the
GPU's queue order one can still sit behind a job that waits on another of our fences, which the 40 ms bound covers); an
unfenced AV1 copy in fence mode waits with a
bounded `poll()` and, past the bound, releases the decoder's pending fences (a GPU reader of that buffer can be queued
behind one of them: a cycle this thread alone could not break, seen as a 10 s stall before the bound existed); every
path a picture can take releases its fence (gen bumps, `av1_refuse`, no-output pictures, teardown, a 500 ms watchdog on
the output thread, AV1 decoders only, every 100 ms, under `out_lock` like every routing); one vgem fd per decoder,
re-opened after `FENCE_ROTATE` fences at a moment with none pending, because vgem never frees a signalled fence's id
slot while the fd lives (the rotation runs `fence_ctx_close` under a `trylock` of `out_lock`: the surfaces' handles on
the old fd are forgotten under their locks before it closes, so no `GEM_CLOSE` can hit a reused number). Fences only
for AV1, only while the output thread runs (`RKVA_SYNC_POLL=1` = none); the fence-mode copy rules follow the same
condition, and other codecs keep 4.5.0's copy path (apart from 7.5.0's wait, below). A vgem import that fails with `ENOMEM` or `EINTR` is retried, up
to `FENCE_IMPORT_TRIES` failures in a row per surface. `RKVA_FENCE` unset, `auto`, `vgem`, `1`, `on`, `yes` = on, `off`, `0`, `no` =
off, anything else logged and off; the node is found by driver name. `surface_import` tells a dma-buf by `fstatfs`
(`DMA_BUF_MAGIC`), so a re-import never waits on the buffer's fences.

Known edge cases left for a later release (from the 5.0.0 review rounds; none is reachable from Chrome, which serialises
its VA calls and imports each buffer once per pool): a concurrent import and destroy of two surfaces on one dma-buf can
leave a stale shared handle (a small leaf lock around import and close would order them); an unfenced copy whose surface
is re-targeted during its bounded wait releases the decoder's fences instead of dropping the outdated picture;
`fence_on` is set just after the output thread starts (harmless: no fence exists before CreateContext returns); a failed
vgem re-open is retried every picture without a log line; a recycled surface slot restarts its generation at 0, so a
dead surface's picture still in flight could match it; the RGA in-fence could be waited on in userspace (a bounded poll,
then no in-fence), which would also settle who closes it (7.5.0 waits in userspace for the copy into a surface's own
buffer, below; the other copies still pass the in-fence, so who closes it stays open). Evidence: `evidence/2026-12-03-write-fence/`.

**The copy waits for its buffer's readers (7.5.0, KI-34).** Outside the fence path a client can still be reading a
surface's own buffer when the next picture is copied into it: a Wayland client gets a buffer back from the compositor
before the compositor's last GPU read of it has run, under the read fence Mesa puts on the dma-buf. Before the copy into an own surface that is neither
`imported` nor `pre_exported`, `assign_mpp_frame` polls the buffer for `POLLOUT` (every fence, read and write) through
`dmabuf_idle_wait`: once with 0 ms, then for at most `COPY_READER_MS` (40 ms). During the wait the routing thread (the
output thread, or the client's own thread without one) counts as one of the surface's waiters, so `vaDestroySurfaces`
waits for it even when another decoder has taken the surface meanwhile; afterwards the generation
and `dying` are checked again and an outdated picture is dropped. Past the bound it copies anyway and logs it
(rate-limited). The RGA gets no in-fence in this case (`own_wait` sets `no_infence`): the BSP kernel's RGA driver
honours an in-fence only for `RGA_BLIT_ASYNC` jobs (`rga_request_submit` in `rga3/rga_job.c`), and librga's blits here
are synchronous, so the in-fence the other RGA copies still pass has never held one back. `out_lock` is held across the
wait, so one `vaEndPicture` or `vaSyncSurface` can sit behind several such waits. Left open: `pre_exported` surfaces
outside fence mode (Chromium, and GStreamer as far as is known; there the wait could queue behind the driver's own AV1
write fence while Chromium holds its VA lock, and a build that waited for them showed older pictures again in Chrome:
169 and 390 steps backward in 20 s, 0 to 3 in every other browser run), `surface_zc_materialize`, MPP reusing a
zero-copy buffer, and an `EINTR` that ends a wait early (logged as busy). Evidence:
`evidence/2026-12-23-wait-for-readers/`.

## Firefox process model

Firefox decodes video in the **RDD (Remote Data Decoder)** sandboxed process.
The VA-API driver runs inside RDD. By default, RDD's seccomp sandbox blocks
`/dev/dri` device access, which prevents MPP from opening the VPU. The
workaround is `MOZ_DISABLE_RDD_SANDBOX=1`.

For a hardened deployment, the correct long-term fix is to add `/dev/dri` and
Rockchip's `/dev/mpp_service` to Firefox's RDD sandbox allow-list (requires
patching Firefox's sandbox policy).

---

## Known limitations (upstream, April 2026 — annotated by the fork)

- H.264 SPS reconstruction uses `level_idc=51` (5.1) unconditionally. *(Still true; harmless
  to MPP, players take the level from the container.)*
- `num_ref_idx_l0/l1_default` in PPS is hardcoded to 0 (= 1 reference). Multi-reference
  B-frame content may require this to match the stream. ***Fixed in the fork (v2.1.2): this
  was exactly the drift/ghosting on B-frame streams (KI-1).***
- Maximum 64 surfaces / 8 concurrent decode contexts. ***Fork: 128 surfaces (v2.1.4).***
- Only H.264 header reconstruction is implemented. HEVC/VP9/AV1 decode paths call
  `do_h264_decode` as a stub. ***Fork: HEVC assembler real since v2.1.0; VP9 decodes; AV1
  since v3.0.0 — the driver re-serialises the OBU headers from the VA parameters (see "AV1 decode pipeline").***

## AI-assisted development notice

This driver was designed and implemented through interactive pair programming
with **Claude Sonnet 4.6** (model ID: `claude-sonnet-4-6`), a large language
model developed by Anthropic.

**Development timeline:** 24 April 2026
**Estimated interactive development time:** ~3–4 hours across two sessions

**AI contributions:**
- Initial architecture design (VA-API vtable layout, object model, ID namespacing)
- Complete `rockchip_drv_video.c` implementation (~1,000 lines)
- H.264 Annex B SPS/PPS reconstruction algorithm (`h264.c`, `bs.h`)
- DRM PRIME 2 / DMABUF surface export implementation
- Iterative debugging: `MPP_FRAME_FLAG_EOS` compatibility, STUB macro issues,
  `max_subpic_formats` libva init requirement, `rk_QuerySurfaceAttrs`
  returning correct attributes for Firefox
- Debian package structure (`debian/`)

**Human contributions:**
- Problem identification and system analysis (RK3588 hardware context)
- Live testing on Orange Pi 5 Plus hardware
- Firefox `about:config` configuration and environment variable tuning
- Validation that video plays correctly with hardware acceleration active
- Code review and approval at each iteration
- License, authorship, and packaging decisions

All code was validated on real hardware by Eduardo García-Mádico Portabella —
EGP Sistemas.
