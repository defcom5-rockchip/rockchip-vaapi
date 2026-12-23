/*
 * rockchip_drv_video.c — VA-API driver for Rockchip RK3588 via MPP
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Copyright (C) 2026 Eduardo García-Mádico Portabella <woodyst@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#define _GNU_SOURCE
#include <va/va_backend.h>
#include <va/va_drmcommon.h>
#include <va/va_backend_vpp.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_buffer.h>

#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/magic.h>
#ifndef DMA_BUF_MAGIC
#define DMA_BUF_MAGIC 0x444d4142                /* "DMAB", the dma-buf pseudo filesystem (Linux 5.3+) */
#endif
/* the sync-file ioctls (Linux 6.0+) for headers that predate them; used by the write fence with or without RGA */
#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file { __u32 flags; __s32 fd; };
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR(DMA_BUF_BASE, 2, struct dma_buf_export_sync_file)
#endif
#ifndef DMA_BUF_IOCTL_IMPORT_SYNC_FILE
struct dma_buf_import_sync_file { __u32 flags; __s32 fd; };
#define DMA_BUF_IOCTL_IMPORT_SYNC_FILE _IOW(DMA_BUF_BASE, 3, struct dma_buf_import_sync_file)
#endif
#ifdef HAVE_RGA
#include <rga/im2d.h>
#include <rga/rga.h>
#include <rga/drmrga.h>
#include <rga/RgaApi.h>
#include <rga/RgaUtils.h>
/* The RGA does not take part in dma-buf implicit fencing.  Before it rewrites
 * a buffer the compositor may still be reading, export that buffer's fences
 * as a sync_file and hand it to the RGA job as in_fence_fd (-1 = no fence).
 * The RGA is a WRITER of the destination, so it asks with DMA_BUF_SYNC_WRITE:
 * on 6.1 (dma-buf.c, dma_resv_usage_rw) that returns every fence on the
 * buffer, the GPU's read fences included (SYNC_READ, until 4.5.0, returned
 * only the write fences).  But the BSP RGA driver honours the in-fence only
 * for RGA_BLIT_ASYNC jobs (rga3/rga_job.c, rga_request_submit), and these
 * blits are synchronous: on that kernel it holds nothing back (measured
 * 2026-12-22: a compositor still reading the buffer saw it rewritten).  The
 * decode copy into a surface's own buffer therefore waits for the readers
 * itself (assign_mpp_frame), except, outside fence mode, for a surface exported
 * before its first decode (Chromium, GStreamer); the late copy of a held
 * zero-copy picture (surface_zc_materialize) does not wait either.  The
 * in-fence stays for the copies that do not wait themselves: it costs one
 * ioctl, and an RGA that runs the job asynchronously honours it.
 * `no_infence`: a fenced copy, an AV1 copy into a buffer the client holds in
 * fence mode (RKVA_FENCE, see "write fence" below), or a copy that waited for
 * the readers itself.  In the first two the export could hand the RGA one of
 * our own write fences to wait on (ours, or one a GPU reader of this buffer is
 * queued behind), which only our output thread signals; the wait for the
 * buffer's readers is done before the copy in that mode (assign_mpp_frame). */
static int rga_read_fence(int dmabuf_fd, bool no_infence)
{
    struct dma_buf_export_sync_file ex = { .flags = DMA_BUF_SYNC_WRITE, .fd = -1 };
    if (no_infence || dmabuf_fd < 0 || ioctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) != 0)
        return -1;
    return ex.fd;
}
static void rga_fence_done(int fence)
{
    /* Who closes the in-fence depends on the pair: librga closes it itself only for RGA_BLIT_ASYNC jobs, and only when
       the kernel's RGA driver is 1.3.0 or newer (user_close_fence); older RGA drivers close it in the kernel during the
       submit.  These blits are synchronous, so on current pairs the fd is still ours; close it only if it is still
       open.  (A number reused in between cannot be told apart; an fd-free wait would avoid the question.) */
    if (fence >= 0 && fcntl(fence, F_GETFD) != -1)
        close(fence);
}
/* Only the two RGA3 cores sit behind an IOMMU on the RK3588 (rk3588s.dtsi:
 * rga3_core0/rga3_core1 have "iommus", rga2 has none).  A job the kernel
 * schedules onto RGA2 with an MPP dma-buf therefore fails to map -- dmesg
 * shows "scheduler core[4] unsupported mm_flag[0x0]" and "map dma buffer
 * error" -- so pin every job to the RGA3 cores instead of letting the
 * scheduler pick.  RGA3 in turn only accepts aligned pixel strides, so
 * check those first and leave anything else to the CPU path. */
#define RGA3_CORES 0x3   /* RGA3_SCHEDULER_CORE0 | RGA3_SCHEDULER_CORE1 */
static inline bool rga3_stride_ok(int wstride_bytes, int hstride, bool ten_bit)
{
    /* wstride is a byte pitch here: 8-bit NV12 needs 16-byte, 10-bit 64-byte
     * alignment (the same rule ffmpeg-rockchip applies in rkrga_common.c). */
    return (hstride % 2) == 0 &&
           (ten_bit ? (wstride_bytes % 64) == 0 : (wstride_bytes % 16) == 0);
}
/* Once per process, whichever thread gets here first: decoders created at the same moment (Firefox's media
 * process) used to race the old test-then-set and could both run c_RkRgaInit(). */
static int rga_legacy_ready = 0;   /* 0 = untried, 1 = ok, -1 = failed */
static pthread_once_t rga_legacy_once = PTHREAD_ONCE_INIT;
static void rga_legacy_init_once(void)
{
    rga_legacy_ready = (c_RkRgaInit() == 0) ? 1 : -1;
}
static inline bool rga_legacy_init(void)
{
    pthread_once(&rga_legacy_once, rga_legacy_init_once);
    return rga_legacy_ready > 0;
}
#endif
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <errno.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "h264.h"
#include "hevc.h"
#include "av1.h"
#include "vpp.h"

/* DRM fourccs spelled out, never as hex literals: KI-3 (v2.0.0–v2.1.2) was
 * DRM_FORMAT_GR1616 mistyped as "GR16" — a fourcc that does not exist. */
#define RK_FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define RK_DRM_FORMAT_NV12   RK_FOURCC('N','V','1','2')   /* 0x3231564e */
#define RK_DRM_FORMAT_P010   RK_FOURCC('P','0','1','0')   /* 0x30313050 */
#define RK_DRM_FORMAT_R8     RK_FOURCC('R','8',' ',' ')   /* 0x20203852 */
#define RK_DRM_FORMAT_GR88   RK_FOURCC('G','R','8','8')   /* 0x38385247 */
#define RK_DRM_FORMAT_R16    RK_FOURCC('R','1','6',' ')   /* 0x20363152 */
#define RK_DRM_FORMAT_GR1616 RK_FOURCC('G','R','3','2')   /* 0x32335247 — "GR32": 16-bit G and R = 32 bpp */

/* ── logging ─────────────────────────────────────────────────── */
static FILE *g_log_fp = NULL;
static void log_init(void) {
    const char *p = getenv("RK_VAAPI_LOG");
    if (!g_log_fp && p && *p) g_log_fp = fopen(p, "a");
}
#include <time.h>
#include <sys/syscall.h>
/* monotonic microsecond clock for the per-step timing in the log */
static inline long long rk_now_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000; }
#define LOG(fmt, ...) do { if (g_log_fp) { \
    long long _t = rk_now_us(); \
    fprintf(g_log_fp, "[rk-vaapi pid=%d tid=%ld t=%lld.%03lld] " fmt "\n", getpid(), (long)syscall(SYS_gettid), _t / 1000, _t % 1000, ##__VA_ARGS__); \
    fflush(g_log_fp); } \
} while(0)

/* ── limits ──────────────────────────────────────────────────── */
#define MAX_CONFIGS   16
#define MAX_CONTEXTS   8
/* 128, up from 64: Chrome's Linux VA-API path (VaapiVideoDecoder +
 * PlatformVideoFramePool) allocates one surface per output frame, sizes the
 * pool at reference-frames + 1 + a renderer estimate, and holds frames while
 * the compositor is busy; a 4K 10-bit stream exhausted 64 (forum report,
 * 2026-09-07: "vaCreateSurfaces (allocate mode) failed"). Not higher: every
 * surface carries a private MPP buffer (3 bytes/px, 19.7 MB at 4K) mapped
 * through the Rockchip DRM IOMMU, whose I/O virtual space is 4 GB —
 * measured 2026-09-06: ~200 4K surfaces -> rockchip_gem_iommu_map ENOSPC and
 * decode failure; 128 keeps 4K under ~2.5 GB with room for MPP's own DPB.
 * Slots cost nothing until a client asks for them. */
#define MAX_SURFACES  128
#define MAX_BUFFERS  256
/* Video processing contexts (VAProfileNone / VAEntrypointVideoProc, see "video processing" below).  They are not
 * decoders: a slot is three words.  Chromium 160 and newer keeps one beside each of its decoders. */
#define MAX_VPP       32

/* VA object ID namespaces */
#define CONFIG_ID_BASE   0x01000000u
#define CONTEXT_ID_BASE  0x02000000u
#define SURFACE_ID_BASE  0x03000000u
#define BUFFER_ID_BASE   0x04000000u
#define VPP_ID_BASE      0x05000000u

/* ── data structures ─────────────────────────────────────────── */

typedef struct {
    bool          used;
    VAProfile     profile;
    VAEntrypoint  entrypoint;
} RKConfig;

typedef struct {
    bool         used;
    VAConfigID   config_id;
    VAProfile    profile;      /* copied from the config at CreateContext: a client may destroy the config first */
    int          width, height;

    MppCtx       mpp;
    MppApi      *mpi;
    MppCodingType coding;

    /* buffers collected between BeginPicture / EndPicture */
    VABufferID   pending[576];   /* Chromium: one slice-parameter buffer per AV1 tile (up to 512) + the rest */
    int          n_pending;

    VASurfaceID  render_target;

    /* FIFO queue of surfaces waiting for MPP decoded frames (in send order) */
    VASurfaceID  decode_queue[64];
    int          dq_head, dq_tail;

    /* H.264 state for SPS/PPS reconstruction */
    VAPictureParameterBufferH264 last_pp;
    bool         sps_sent;

    /* HEVC state for VPS/SPS/PPS reconstruction (Deep Ink phase 1.5) */
    VAPictureParameterBufferHEVC last_pp_hevc;
    VAIQMatrixBufferHEVC last_iq_hevc;     /* the client's scaling lists for the picture */
    bool         have_iq_hevc;
    uint8_t      hevc_pps_last[8192];      /* the PPS last sent to MPP: the next picture's is sent only when it differs */
    int          hevc_pps_last_len;
    bool hevc_rewrite_rps;       /* the stream's SPS had RPS sets / long-term entries: slice headers are rewritten */
    bool hevc_rewrite_warned;
    bool     hevc_iq_warned;        /* one-time log: client scaling lists with a zero entry */
    bool     h264_initqp_warned;    /* one-time log: the init QP value contradicted the client guess */
    bool     av1_size_warned;       /* one-time log: AV1 picture larger than its surface (KI-13) */
    int  h264_l0_minus1, h264_l1_minus1;   /* learned PPS num_ref_idx_lX_default_active_minus1 (0 until a slice teaches us) */
    VAIQMatrixBufferH264 last_iq;          /* the client's scaling lists for the picture (ffmpeg sends them every picture) */
    bool         have_iq;
    uint8_t      h264_pps_last[2048];      /* the PPS last sent to MPP: the next picture's PPS is sent only when it differs */
    int          h264_pps_last_len;
    /* Field pictures: MPP decodes a complementary field pair into one frame and outputs it once, with the PTS of
       the first field.  The client decodes both fields into one surface with two Begin/EndPicture rounds, so the
       second field must keep the surface's generation and must not add a second decode_queue entry. */
    bool         h264_expect_second_field; /* the last picture was a first field; the next picture on the same surface is its pair */
    VASurfaceID  h264_field_sid;
    bool         h264_second_field;        /* this picture was taken as a second field in BeginPicture */
    uint32_t     h264_field_parity;        /* VA_PICTURE_H264_TOP/BOTTOM_FIELD of the last picture */
    uint16_t     h264_field_frame_num;     /* its frame_num: the pair shares it */
    /* Serialises MPP output handling for this context: decode_get_frame, assign_mpp_frame and the
       decode_queue head/tail. Taken by the decoding thread (EndPicture) and by any thread in
       vaSyncSurface; also guards the slot's lifetime (claim in CreateContext, teardown and clear in
       DestroyContext). It lives as long as the driver: initialised for every slot in __vaDriverInit,
       destroyed in rk_Terminate, and never cleared, so a thread still in vaSyncSurface on a context
       that is being destroyed waits on a valid mutex and then sees `used` false. MUST stay the last
       member: CTX_CLEAR stops short of it. Lock order: av1_lock, then out_lock, then a surface's lock. Not held
       across the retry sleeps; it is held while a frame is copied out (assign_mpp_frame). */
    /* AV1: the re-serialiser's state (see av1.h / do_av1_decode) */
    VADecPictureParameterBufferAV1 last_pp_av1;
    bool         have_pp_av1;
    GstAV1SequenceHeaderOBU av1_seq;
    bool         av1_seq_sent;
    bool         av1_seq_ever;    /* MPP was handed a sequence header at least once */
    struct {
        bool        valid;        /* a frame is held back until the next one reveals its refresh_frame_flags */
        bool        forced;       /* already decoded once with refresh_frame_flags = 0 (client synced it early) */
        bool        held;         /* that early decode asked MPP to hold the picture: its slots are committed later, no re-decode */
        uint8_t     hold_token;   /* the 'H' token; the 'C' must carry it */
        VASurfaceID surface;
        VASurfaceID ref_surface;  /* pp.current_frame: how later pictures refer to this one (== surface in every client seen) */
        VASurfaceID out_surface;  /* where the picture lands: pp.current_display_picture when the client gave a separate one (film grain), else surface */
        uint32_t    out_gen;      /* out_surface's gen when this picture was handed to us */
        uint32_t    ref_gen;      /* ref_surface's gen then */
        VADecPictureParameterBufferAV1 pp;
        uint8_t    *tiles_buf;    /* copies of the tile payloads (the client destroys its buffers after EndPicture) */
        size_t      tiles_len, tiles_cap;
        Av1Tile     tiles[512];
        int         ntiles;
    } av1_pending;
    /* Output thread (see out_thread_main): the only caller of decode_get_frame while it runs, blocking in MPP's
       output queue, so vaSyncSurface waits on the surface's condition variable instead of polling MPP. */
    pthread_t       out_thread;
    bool            out_started, out_stop;
    /* Zero-copy only while the client is seen to take a new handle for every picture it shows (Firefox; mpv's
       hwdec_vaapi under vo=gpu and gpu-next): a handle is then MPP's buffer of that one picture.  Not every client
       does.  mpv's vo_dmabuf_wayland keeps one wl_buffer per VASurfaceID and exports only until it holds 15 of them,
       again after every seek or reconfiguration, and never calls vaSyncSurface; Chromium and GStreamer import each
       surface once, at pool creation.  They show a surface's later pictures through the handle they have, so every
       picture must be in the surface's own buffer.  Set and cleared with the evidence below (see "zero-copy
       evidence"), read by assign_mpp_frame. */
    bool            zc_ok;
    bool            zc_fit;         /* the decoder's last frame was one zero-copy can keep (8-bit NV12, 64-aligned
                                       stride): written by assign_mpp_frame, read where zc_ok is set */
    bool            av1_defer;      /* MPP accepted the deferred-refresh commands on this decoder */
    uint8_t         rkva_token;     /* last hold token sent */
    unsigned        life;           /* unique per claim (g_ctx_life), 0 once cleared: a waiter that sees it change
                                       knows its decoder was destroyed */
    /* The evidence for zc_ok, under RKDriver.zc_lock (see "zero-copy evidence"): the pictures the client is expected
       to show are numbered in decoding order, and each gets one verdict, "taken" or "missed". */
    uint32_t        zc_head;        /* pictures numbered so far: the next one's number */
    uint32_t        zc_tail;        /* the oldest picture without a verdict; zc_head - zc_tail <= ZC_WINDOW */
    uint64_t        zc_seen;        /* bit i: picture zc_tail + i was taken, and waits for the pictures before it */
    unsigned        zc_credit;      /* +1 per picture taken, minus one proof per picture missed; zc_ok while it is
                                       at least one proof (ZC_PROOF + zc_nsurf) */
    unsigned        zc_nsurf;       /* surfaces this decoder has put numbered pictures into */
    bool            zc_told;        /* the first missed picture is logged whatever the credit */
    /* AV1: which picture MPP holds in each of its 8 reference slots (surface + its gen), as the refresh masks we sent
       say.  The synthesised show_existing of a KEY must name a slot that really holds that KEY: the old guess (slot 0
       when the KEY's mask had been cleared) showed whatever MPP had there -- with the deferred refresh, a picture MPP had
       already output, which MPP then released twice (mpp_buffer_ref_dec "non-positive ref_count", Chromium 48delayed). */
    VASurfaceID     av1_mslot[8];
    uint32_t        av1_mslot_gen[8];
    /* AV1 pacing for a client that never waits on its pictures (see av1_pace): EndPictures since the client last
       waited on a surface this context rendered into, and the last 8 pictures' surfaces with their gen. */
    int             pics_since_wait;
    unsigned        pace_n;
    VASurfaceID     pace_sid[8];
    uint32_t        pace_gen[8];
    unsigned        pace_checked, pace_waited;   /* pictures paced / that had to wait, since the last summary line */
    int             start_left;     /* AV1 start window: shown pictures still to be decoded before EndPicture returns */
    bool            importer;       /* the client exported a surface before this context first decoded into it:
                                       it imports surfaces once and samples them later (Chromium, GStreamer) */
    long long       start_us;       /* time EndPicture spent on the start-window pictures */
    unsigned        start_shown;    /* shown pictures waited for in the start window */
    long long       start_t0;       /* rk_now_us() at the context's first paced picture (0 = none yet) */
    bool            start_logged;   /* "start window done" logged */
    long long       pace_us, pace_max_us;
    /* write fence (RKVA_FENCE): attached / refused busy / failed / signalled late by the watchdog / reader waits
       broken, since the last "fence:" summary line */
    unsigned        fence_ok, fence_busy, fence_err, fence_late, fence_cycle;
    long long       fence_sweep_us;   /* the output thread's last watchdog sweep (rk_now_us) */
    bool            fence_on;         /* this decoder fences: AV1, output thread running, vgem present (set once at create) */
    unsigned        fence_sf, fence_sfcut;   /* busy buffers fenced through a sync file; their reader waits that hit the bound */
    int             vg_fd1;         /* this decoder's vgem fd + 1 (0 = none yet): its fence ids and GEM handles live and die with it */
    unsigned        vg_epoch;       /* identifies vg_fd1 across re-opens: a surface's handle is valid only while the epochs match */
    unsigned        vg_attached;    /* fences attached on vg_fd1 (re-opened at FENCE_ROTATE, at a moment with none pending) */
    bool            vg_open_failed; /* the vgem node could not be opened for this decoder: logged once, not retried */
    /* AV1 packets go to MPP from a per-context submit thread (see av1_put): the client's EndPicture never waits on
       MPP_ERR_BUFFER_FULL.  sub_lock/sub_cv live while sub_started. */
    struct RkPkt   *sub_head, *sub_tail;
    int             sub_count;      /* packets queued and not yet accepted by MPP */
    bool            sub_started, sub_stop;
    void           *sub_drv;
    pthread_t       sub_thread;
    pthread_mutex_t sub_lock;
    pthread_cond_t  sub_cv, sub_room;
    pthread_mutex_t out_lock;
    pthread_mutex_t av1_lock;   /* serialises the AV1 submit policy between EndPicture (decoder thread) and vaSyncSurface (any
                                   thread).  Driver lifetime like out_lock.  Lock order: av1_lock, then out_lock, then a surface. */
} RKContext;

static unsigned g_ctx_life;   /* source of RKContext.life */
#define PACE_AFTER 32         /* pictures without a wait before AV1 pacing comes back on (see av1_pace) */
#define PACE_START_DEFAULT 25 /* RKVA_PACE_START default: 12 left stale/green frames on screen at a first play, 25 none */
#define PACE_START_MS_DEFAULT 0 /* RKVA_PACE_START_MS default */
#define PACE_CAP_MS 150       /* longest pacing wait: Chromium holds its process-wide VA lock across vaEndPicture.
                                 Measured at 4K60 in Chromium: mean 12-14 ms, max 62 ms playing, 91 ms around seeks */
#define PACE_CAP_SELF_MS 3000 /* start window: wait for the picture itself until it is decoded; 3 s (vaSyncSurface's limit)
                                 only so that a decoder that never outputs cannot hang the client */
#define PACE_CAP_START_MS 1500 /* for a decoder's first 4 pictures: MPP's info change and buffer allocation put the
                                 first output up to 133 ms after mpp_init at 4K (mpv, 53 starts) */
#define PACE_SUMMARY 600      /* paced pictures per "pace:" summary line */
#define FENCE_IMPORT_TRIES 3  /* failed vgem imports in a row (ENOMEM, EINTR) per surface before it goes unfenced */
#define FENCE_DEFAULT 1       /* RKVA_FENCE unset: 1 = auto (fences wherever a vgem node exists, silently off elsewhere), 0 = off */
#define FENCE_LATE_MS 500     /* write fence: a picture whose output never came is released after this (watchdog) */
#define FENCE_SUMMARY 600     /* fences attached per "fence:" summary line */
#define FENCE_ROTATE 20000    /* fences per vgem fd before it is re-opened: vgem keeps a signalled fence's id slot until the fd closes */
#define FENCE_READER_MS 40    /* unfenced write into a client's buffer: longest wait for its GPU readers before our pending fences
                                 are released to break a cycle (see assign_mpp_frame) ... */
#define FENCE_READER_MS2 200  /* ... and after that release, before the write goes ahead regardless */
#define COPY_READER_MS 40     /* decode copy into a surface's own buffer: longest wait for its GPU readers, per copy */
/* AV1 start window (see av1_pace): shown pictures of a new decoder that EndPicture decodes and waits for itself */
#define PACE_START_ALL (1 << 29)   /* RKVA_PACE_START=all: every shown picture */
static int pace_start_ms(void) {   /* RKVA_PACE_START_MS: the window also lasts at least this long */
    static int v = -1;
    if (v < 0) { const char *e = getenv("RKVA_PACE_START_MS"); int n = e ? atoi(e) : PACE_START_MS_DEFAULT; v = n < 0 ? 0 : n > 10000 ? 10000 : n; }
    return v;
}
static int pace_start_n(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RKVA_PACE_START");
        if (e && !strcmp(e, "all")) v = PACE_START_ALL;
        else { int n = e ? atoi(e) : PACE_START_DEFAULT; v = n < 0 ? 0 : n > 64 ? 64 : n; }
    }
    return v;
}

/* Clear a context slot but keep its out_lock (the last member, see above). */
#define CTX_CLEAR(c) memset((c), 0, offsetof(RKContext, out_lock))
_Static_assert(offsetof(RKContext, out_lock) + 2 * sizeof(pthread_mutex_t) == sizeof(RKContext),
               "out_lock and av1_lock must be the last members of RKContext: CTX_CLEAR keeps everything after out_lock");

typedef struct {
    bool         used;
    int          width, height;

    /* Bit depth the CLIENT asked for at vaCreateSurfaces (RT format / pixel-format
     * attribute). Until a frame has been decoded, every description of this surface
     * (ExportSurfaceHandle, DeriveImage, GetImage) must follow it: Chrome exports a
     * surface BEFORE decoding into it, and deciding from the (not yet existing) frame
     * described every 10-bit surface as 8-bit NV12 — garbled, then green (KI-8). */
    bool         rt_10bit;

    /* filled after decode */
    MppFrame     frame;          /* always NULL (kept for ABI compat) */

    /* 8-bit zero-copy (RKVA_ZERO_COPY, default on): the decoded MppFrame is kept instead of being copied into
     * priv_buf, and ExportSurfaceHandle hands out MPP's own buffer with MPP's strides.  It is released when the
     * client renders into the surface again (BeginPicture -- the VA contract: a client does not reuse a surface it
     * is still displaying), on DestroySurfaces/DestroyContext/Terminate.  A client that reads the surface without
     * exporting it after this decode (Chromium imports once at pool creation; vaDeriveImage/vaGetImage users)
     * gets the old copy instead: surface_zc_materialize() copies into priv_buf at vaSyncSurface/DeriveImage/
     * GetImage time.  MPP never writes a buffer while a frame holds it (refcounted), so a reference picture that is
     * exported stays intact.  zc_prev keeps an exported frame alive if a second output lands on the same surface.
     * A handle is then MPP's buffer of one picture and says nothing about the surface's next one, so frames are kept
     * only for a decoder whose client takes a new handle for every picture it shows (RKContext.zc_ok). */
    MppFrame     zc_frame, zc_prev;
    int          zc_fd;          /* zc_frame's buffer fd (owned by MPP, valid while the frame is held) */
    int          zc_hs, zc_vs;   /* MPP's strides for that frame */
    size_t       zc_size;
    bool         zc_exported;    /* handed to the client by ExportSurfaceHandle since it arrived */
    /* Zero-copy evidence (RKContext.zc_ok), under `lock`: the picture in this surface is number zc_num of the
       decoder whose RKContext.life is zc_life, zc_wait says that it has no verdict yet, zc_ev what the client has
       done with it so far (ZC_EV_*), and zc_took that its verdict was "taken" (while it is still the surface's
       picture: a later read through an image takes that back). */
    unsigned     zc_life;
    uint32_t     zc_num;
    bool         zc_wait;
    bool         zc_took;
    uint8_t      zc_ev;
    int          prime_fd;       /* dup'd fd to priv_buf, stable for surface lifetime */
    int          hstride;
    int          vstride;

    /* Dedicated per-surface DMA-BUF used as permanent output buffer.
     * Decoded pixels are copied here in assign_mpp_frame so MPP can
     * immediately reuse its internal 3-buffer pool, preventing the
     * buffer aliasing that causes wrong frames in Firefox's compositor.
     * Also serves as the pre-decode placeholder for ExportSurfaceHandle
     * capability probes (Firefox DMABUF probe before any decode). */
    MppBufferGroup priv_group;
    MppBuffer      priv_buf;

    MppFrameFormat fmt;     /* pixel format of last decoded frame (0 = NV12 default) */
    bool         decoded;
    VAContextID  ctx_id;   /* context currently decoding into this surface */
    Av1RefInfo   av1;      /* AV1: order hint / frame type / saved global motion of the picture decoded here */
    uint32_t     gen;      /* bumped each time the surface becomes a render target again; AV1 packets carry it in the
                              PTS high word so an output still in flight for its previous picture cannot complete the
                              new one (assign_mpp_frame drops it) */
    uint8_t      av1_mask; /* AV1: refresh_frame_flags it was submitted with (0xff = full refresh) */
    /* Threads waiting on `cond` or polling this surface (vaSyncSurface, AV1 pacing), or a thread routing a picture
       that waits for the GPU readers of its buffer (assign_mpp_frame), under `lock`.  DestroySurfaces
       sets `dying`, broadcasts and waits until `waiters` is 0 before it destroys `cond` and `lock`; a waiter leaves
       as soon as it sees `dying` (the routing thread only after its poll, so at most COPY_READER_MS later), and the
       last one out broadcasts. */
    int          waiters;
    bool         dying;
    bool         pre_exported;   /* exported before anything was decoded into it (Chromium's import at creation) */
    /* Imported surface: vaCreateSurfaces was given the client's own dma-buf (VASurfaceAttribMemoryType = DRM_PRIME
       or DRM_PRIME_2 plus an external buffer descriptor, see surface_import).  priv_buf is then that buffer (an MPP
       import of it, no priv_group), prime_fd a dup of it and hstride/vstride the client's layout, so every reader
       and writer of priv_buf works on the client's memory.  Set once at creation, never changed. */
    bool         imported;
    /* The picture meant for this surface is not in it and never will be: it could not be put there (an imported
       surface and a picture of the other bit depth, see rk_copy_into_surface; `decoded` is set all the same, so that
       nobody waits for it), or its decoder was destroyed first (rk_DestroyContext; `decoded` stays clear and ctx_id
       is 0, so nobody waits either).  vaSyncSurface reports a decoding error instead of success.  Cleared when the
       surface becomes a render target again.  Under `lock`. */
    bool         decode_failed;
    int          imp_rows;       /* picture rows the client's buffer can take (its chroma plane may be shorter than vstride / 2) */
    size_t       imp_size;       /* usable bytes of the client's buffer */
    /* Write fence on a surface whose buffer the client holds (imported, or a placeholder exported before decoding;
       RKVA_FENCE, see "write fence" below).  Under `lock`. */
    uint32_t     vg_handle;      /* the buffer as a GEM handle on fd vg_hfd1 - 1 (0 = none) */
    int          vg_hfd1;        /* fd + 1 the handle lives on */
    unsigned     vg_epoch;       /* that fd's epoch (RKContext.vg_epoch); another epoch = the handle died with its fd */
    int          vg_prime_fd;    /* the prime_fd the handle was imported from (surface_grow changes it) */
    bool         vg_bad;         /* vgem cannot import the buffer: no fences on this surface (set at once, or after
                                    FENCE_IMPORT_TRIES ENOMEM/EINTR failures in a row) */
    uint8_t      vg_tries;       /* passing import failures (ENOMEM, EINTR) in a row */
    bool         vg_busy;        /* busy at attach and the sync-file path failed too: this gen's copy runs unfenced */
    int          vg_snap1;       /* busy at attach, fenced through a sync file: fd + 1 of a sync_file of the GPU readers
                                    the buffer had then (the copy waits for exactly those); 0 = none */
    uint32_t     vg_fence;       /* the fence attached for the picture of gen vg_gen (0 = none pending) */
    int          vg_sigfd1;      /* fd + 1 to signal it on */
    uint32_t     vg_gen;
    long long    vg_t0;          /* attach time (rk_now_us), for the watchdog */
    pthread_mutex_t  lock;
    pthread_cond_t   cond;
} RKSurface;

/* The surface's bit depth as the client must see it: the decoded frame's format once
 * one exists, the created format before that (see rt_10bit). */
static inline bool surf_is_10bit(const RKSurface *s) {
    if (s->imported) return s->rt_10bit;     /* the client's buffer: its depth is the one its fourcc named, for good */
    return s->decoded ? MPP_FRAME_FMT_IS_YUV_10BIT(s->fmt) : s->rt_10bit;
}

typedef struct {
    bool           used;
    VABufferType   type;
    unsigned int   size;
    unsigned int   num_elements;
    unsigned int   max_elements; /* the count the data was allocated for (vaBufferSetNumElements may only lower it) */
    void          *data;
    bool           borrowed;   /* data points into an MPP buffer: do not free */
    unsigned short img_w, img_h; /* VAImage buffers: the size the image was created with (bounds for GetImage) */
} RKBuffer;

/* A video processing context (see "video processing" below): the surface it writes between vaBeginPicture and
   vaEndPicture, and how many blits have gone into it since. */
typedef struct {
    bool         used;
    VASurfaceID  target;       /* VA_INVALID_SURFACE outside a picture */
    unsigned     layers;
} RKVpp;

typedef struct {
    RKConfig   configs [MAX_CONFIGS];
    RKContext  contexts[MAX_CONTEXTS];
    RKSurface  surfaces[MAX_SURFACES];
    RKBuffer   buffers [MAX_BUFFERS];
    RKVpp      vpp     [MAX_VPP];        /* claimed and released under obj_lock */
    /* Guards claiming and releasing buffer slots. vaCreateBuffer used to find a free slot and mark it used in
       two unlocked steps; a decoding thread creating slice/parameter buffers and another thread creating image
       buffers (vaCreateImage/vaDeriveImage, e.g. ffmpeg's hwframe transfer) could claim the same slot. One
       thread's vaDestroyBuffer then wiped the other's buffer ("invalid VABufferID" on map, "invalid
       VASurfaceID" from vaGetImage, which reports a missing image buffer that way) or freed a borrowed MPP
       mapping (malloc(): invalid size / corrupted top size). Held only to claim or release a slot. */
    pthread_mutex_t buf_lock;
    /* Guards claiming and releasing config and surface slots, for the same reason. Firefox shares one VADisplay
       between all decoders in its media process (VADisplayHolder), so several decoders starting at once create
       configs and surface pools on one driver instance concurrently. Context slots are claimed under their own
       out_lock instead. */
    pthread_mutex_t obj_lock;
    /* Guards every context's zero-copy evidence (RKContext.zc_head to zc_nsurf, and the writers of zc_ok), and a
       context slot's `used` and `life` as that code reads them: held where a slot is cleared or claimed.  A leaf
       lock like the two above, taken under out_lock or a surface's lock; under it, nothing but a log line. */
    pthread_mutex_t zc_lock;
    bool            exports_decoded; /* ExportSurfaceHandle was called on a decoded surface: an exporting client */
} RKDriver;

/* ── helpers ─────────────────────────────────────────────────── */

static RKDriver *drv_from_ctx(VADriverContextP ctx) {
    return (RKDriver *)ctx->pDriverData;
}

static RKConfig *config_by_id(RKDriver *d, VAConfigID id) {
    unsigned idx = id - CONFIG_ID_BASE;
    return (idx < MAX_CONFIGS && d->configs[idx].used) ? &d->configs[idx] : NULL;
}

static RKContext *context_by_id(RKDriver *d, VAContextID id) {
    unsigned idx = id - CONTEXT_ID_BASE;
    return (idx < MAX_CONTEXTS && d->contexts[idx].used) ? &d->contexts[idx] : NULL;
}

static RKSurface *surface_by_id(RKDriver *d, VASurfaceID id) {
    unsigned idx = id - SURFACE_ID_BASE;
    return (idx < MAX_SURFACES && d->surfaces[idx].used) ? &d->surfaces[idx] : NULL;
}

static RKBuffer *buffer_by_id(RKDriver *d, VABufferID id) {
    unsigned idx = id - BUFFER_ID_BASE;
    return (idx < MAX_BUFFERS && d->buffers[idx].used) ? &d->buffers[idx] : NULL;
}

/* A context id of the video processing kind (its own id range: context_by_id() never finds one, and the reverse). */
static RKVpp *vpp_by_id(RKDriver *d, VAContextID id) {
    unsigned idx = id - VPP_ID_BASE;
    return (idx < MAX_VPP && d->vpp[idx].used) ? &d->vpp[idx] : NULL;
}

/* ── zero-copy evidence ──────────────────────────────────────────
 * With zero-copy (RKSurface.zc_frame) an exported handle is MPP's buffer of ONE picture, not the surface's storage:
 * once the client renders into the surface again, MPP is free to decode any other picture into that buffer.  That is
 * right for a client that takes a new handle for every picture it shows, and wrong pictures for one that keeps a
 * handle and shows the surface's later pictures through it (RKContext.zc_ok names both kinds).  A handle that has
 * been handed out cannot be repaired, so for the second kind zero-copy must never come on, not even for a while.
 * Up to 5.0.0 one surface exported again after a new decode turned it on, which the first 15 pictures of mpv's
 * vo_dmabuf_wayland do: pictures out of order from then on (KI-26).
 *
 * The evidence.  The pictures the client is expected to show are numbered in decoding order (zc_track; hidden VP8,
 * VP9 and AV1 pictures are left out: a client shows those, if at all, without another decode).  Each gets one
 * verdict.  "Taken": the client called ExportSurfaceHandle AND vaSyncSurface on the surface, in either order, after
 * the picture's EndPicture and before the surface was rendered into again.  That is what va.h asks of a client that
 * reads a picture through a new handle ("This does not perform any synchronisation.  If the contents of the surface
 * will be read, vaSyncSurface() must be called before doing so"), and what Firefox, mpv's hwdec_vaapi, FFmpeg's DRM
 * mapping and VLC do for every picture.  vo_dmabuf_wayland never calls vaSyncSurface, so no sequence of seeks, loops
 * or reconfigurations makes it look like one of them.  "Missed": the surface was rendered into again or destroyed
 * first, or ZC_WINDOW later pictures were numbered first.  Verdicts are counted in picture order: a picture without
 * one holds back those after it.
 * A picture read through an image (vaDeriveImage, vaGetImage) reached the client through the surface's own buffer,
 * whatever else was done with it: it is never "taken", and if it had been, it costs a proof like a missed one
 * (zc_image_locked).  Somebody else in the client's process may sync a surface the VO exported: mpv's screenshot of
 * a hardware frame is FFmpeg's download, vaSyncSurface and then vaDeriveImage, and with "screenshot each-frame" that
 * completed the evidence for every picture vo_dmabuf_wayland exported.
 *
 * The rule.  A credit: +1 for each picture taken, up to ZC_CREDIT_CAP proofs; minus one proof for each picture
 * missed, not below 0.  A proof is ZC_PROOF + zc_nsurf pictures.  Zero-copy is on while the credit is at least one
 * proof: from nothing it takes a proof's worth of pictures in a row, each taken, to come on, and a client with two
 * proofs or more to its credit keeps it through a picture it decodes and does not show.
 *
 * Why count at all, when the sync already tells today's clients apart: a client may keep handles and still sync the
 * pictures it exports.  Take one that keeps a handle per surface once it holds 15 and forgets them all at a seek.
 * Between two seeks it takes at most 15 + S - 1 pictures (15 until it holds 15 handles, then one for each surface it
 * holds none for; S = zc_nsurf).  At a seek it drops a picture it has decoded and not shown (mpv keeps two decoded
 * frames), and of the pictures decoded after that one only B pictures shown before it can have been taken: at most
 * 16 (x264 and x265 stop there).  So it never has more than 30 + S taken between two missed, two short of a proof,
 * and each missed picture puts its credit back to 0.  What that leaves open is in docs/DEVELOPMENT.md.
 * ────────────────────────────────────────────────────────────── */
#define ZC_PROOF      32      /* 15 handles + 16 B pictures + 1 (see above) */
#define ZC_CREDIT_CAP 4       /* proofs a credit can hold: three pictures missed in a row are absorbed, not four */
#define ZC_WINDOW     64      /* a picture still not taken when this many later ones have been numbered is "missed" */
_Static_assert(ZC_WINDOW == 64, "RKContext.zc_seen holds one bit per picture of the window, and a log line names it");
#define ZC_EV_EXPORT  1u      /* RKSurface.zc_ev: ExportSurfaceHandle on the waiting picture ... */
#define ZC_EV_SYNC    2u      /* ... and the client's own vaSyncSurface on it */
#define ZC_EV_IMAGE   4u      /* vaDeriveImage or vaGetImage on it: read through the surface's own buffer */
static bool zc_enabled(void);

/* Caller holds d->zc_lock.  The decoder a surface's zc_life names, if it still exists. */
static RKContext *zc_ctx_locked(RKDriver *d, unsigned life) {
    for (int i = 0; life && i < MAX_CONTEXTS; i++)
        if (d->contexts[i].used && d->contexts[i].life == life) return &d->contexts[i];
    return NULL;
}

/* Caller holds d->zc_lock.  One proof comes off the credit for picture num, and zero-copy goes off unless a proof
   is left.  sid, what and when are for the log (sid 0 = not known). */
static void zc_charge_locked(RKDriver *d, RKContext *c, uint32_t num, VASurfaceID sid, const char *what, const char *when) {
    unsigned need = ZC_PROOF + c->zc_nsurf, before = c->zc_credit;
    c->zc_credit = before >= need ? before - need : 0;
    bool was_on = __atomic_load_n(&c->zc_ok, __ATOMIC_ACQUIRE), on = was_on && c->zc_credit >= need;
    if (was_on && !on) __atomic_store_n(&c->zc_ok, false, __ATOMIC_RELEASE);
    /* the first one of a decoder, and then only those that cost something: not every picture of a client that
       takes none */
    if (g_log_fp && (was_on || before || !c->zc_told)) {
        char where[32] = "";
        if (sid) snprintf(where, sizeof where, " (surface 0x%x)", (unsigned)sid);
        LOG("zero-copy: context 0x%x: picture %u%s was %s %s: credit %u -> %u of %u needed, %s",
            (unsigned)(CONTEXT_ID_BASE + (unsigned)(c - d->contexts)), num, where, what, when, before, c->zc_credit,
            need, on ? "zero-copy stays on" : was_on ? "zero-copy off" : "pictures are copied");
        c->zc_told = true;
    }
}

/* Caller holds d->zc_lock.  Picture num, still in the window, is "missed": it costs a proof.  The pictures before it
   leave the window with it: a verdict for one of them would be counted out of order. */
static void zc_miss_locked(RKDriver *d, RKContext *c, uint32_t num, VASurfaceID sid, const char *what, const char *when) {
    uint32_t n = num - c->zc_tail + 1;
    c->zc_seen = n < ZC_WINDOW ? c->zc_seen >> n : 0;
    c->zc_tail = num + 1;
    zc_charge_locked(d, c, num, sid, what, when);
}

/* Caller holds d->zc_lock.  Count the "taken" verdicts that no earlier picture holds back any more, and turn
   zero-copy on when the credit is a proof -- for a decoder whose frames zero-copy can keep (not 10-bit, not a stride
   that is no multiple of 64: those are copied whatever the client does, and their log should not say otherwise). */
static void zc_count_locked(RKDriver *d, RKContext *c) {
    unsigned need = ZC_PROOF + c->zc_nsurf;
    while (c->zc_seen & 1) {
        c->zc_seen >>= 1; c->zc_tail++;
        if (c->zc_credit < ZC_CREDIT_CAP * need) c->zc_credit++;
    }
    if (c->zc_credit >= need && zc_enabled() && __atomic_load_n(&c->zc_fit, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&c->zc_ok, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&c->zc_ok, true, __ATOMIC_RELEASE);
        LOG("zero-copy: context 0x%x: credit %u of %u needed (%u surfaces), every picture exported and synced: zero-copy on",
            (unsigned)(CONTEXT_ID_BASE + (unsigned)(c - d->contexts)), c->zc_credit, need, c->zc_nsurf);
    }
}

/* what the client did with a picture it did not take, for the log */
static const char *zc_what(unsigned ev) {
    return ev & ZC_EV_IMAGE ? "read through an image of the surface" : ev == ZC_EV_EXPORT ? "exported but not synced" :
           ev == ZC_EV_SYNC ? "synced but not exported" : "neither exported nor synced";
}

/* Caller holds s->lock.  The picture in the surface gets its verdict, if it still waits for one: "taken" when
   missed is NULL, else "missed", missed saying when (for the log). */
static void zc_verdict_locked(RKDriver *d, RKSurface *s, VASurfaceID sid, const char *missed) {
    if (missed) s->zc_took = false;              /* the surface's picture is over: nothing left to take back */
    if (!s->zc_wait) return;
    s->zc_wait = false;
    s->zc_took = !missed;
    pthread_mutex_lock(&d->zc_lock);
    RKContext *c = zc_ctx_locked(d, s->zc_life);
    /* in the window: neither its age nor a "missed" for a later picture has settled it already */
    if (c && s->zc_num - c->zc_tail < c->zc_head - c->zc_tail) {
        if (missed) zc_miss_locked(d, c, s->zc_num, sid, zc_what(s->zc_ev), missed);
        else        c->zc_seen |= (uint64_t)1 << (s->zc_num - c->zc_tail);
        zc_count_locked(d, c);
    }
    pthread_mutex_unlock(&d->zc_lock);
}

/* Caller holds s->lock.  The client exported the surface or synced it (ev): once it has done both for the picture
   that waits there, and has not read it through an image, the picture is "taken". */
static void zc_evidence_locked(RKDriver *d, RKSurface *s, VASurfaceID sid, unsigned ev) {
    if (!s->zc_wait) return;                     /* nothing decoded into it, or this picture has its verdict */
    s->zc_ev |= (uint8_t)ev;
    if (s->zc_ev == (ZC_EV_EXPORT | ZC_EV_SYNC)) zc_verdict_locked(d, s, sid, NULL);
}

/* Caller holds s->lock.  The client reads the surface through an image (vaDeriveImage, vaGetImage): its picture
   reaches the client through the surface's own buffer, so it is not one the client took through a new handle,
   whatever else was done with it (see "zero-copy evidence").  A client that does take a handle per picture and
   now and then makes a screenshot pays one proof for it, which a full credit covers. */
static void zc_image_locked(RKDriver *d, RKSurface *s, VASurfaceID sid) {
    if (s->zc_wait) { s->zc_ev |= ZC_EV_IMAGE; return; }   /* no verdict yet: "missed" when its surface is used again */
    if (!s->zc_took) return;                     /* no numbered picture here, or missed or taken back already */
    s->zc_took = false;
    pthread_mutex_lock(&d->zc_lock);
    RKContext *c = zc_ctx_locked(d, s->zc_life);
    if (c) {
        const char *what = "exported and synced, but then read through an image of the surface", *when = "(vaDeriveImage or vaGetImage)";
        /* still held back by an earlier picture: missed like any other; counted already: its proof comes off */
        if (s->zc_num - c->zc_tail < c->zc_head - c->zc_tail) zc_miss_locked(d, c, s->zc_num, sid, what, when);
        else zc_charge_locked(d, c, s->zc_num, sid, what, when);
        zc_count_locked(d, c);
    }
    pthread_mutex_unlock(&d->zc_lock);
}

/* A picture the client is expected to show has gone to the decoder for surface sid: number it.  Called on the
   client's decoding thread, after the BeginPicture that gave the surface's previous picture its verdict. */
static void zc_track(RKDriver *d, RKContext *c, VASurfaceID sid) {
    RKSurface *s = surface_by_id(d, sid);
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    /* a picture still waiting here was replaced where no verdict is given: an H.264 picture that BeginPicture took
       for the second field of a pair and that turned out to be a new one */
    zc_verdict_locked(d, s, sid, "before another picture replaced it");
    pthread_mutex_lock(&d->zc_lock);
    if (c->zc_head - c->zc_tail == ZC_WINDOW) {  /* the window is full: its oldest picture has waited long enough */
        zc_miss_locked(d, c, c->zc_tail, 0, "not exported and synced", "while 64 later pictures were decoded");
        zc_count_locked(d, c);
    }
    if (s->zc_life != c->life) {                 /* this decoder's first picture for the surface */
        s->zc_life = c->life;
        if (c->zc_nsurf < MAX_SURFACES) c->zc_nsurf++;
    }
    s->zc_num  = c->zc_head++;
    s->zc_wait = true;
    s->zc_took = false;
    s->zc_ev   = 0;
    pthread_mutex_unlock(&d->zc_lock);
    pthread_mutex_unlock(&s->lock);
}

/* zero-copy helpers (defined with assign_mpp_frame) */
static void surface_zc_materialize(RKDriver *d, RKSurface *s, bool keep_exported);
static void surface_zc_take_locked(RKSurface *s, MppFrame *a, MppFrame *b);
static void zc_drop2(MppFrame a, MppFrame b);

static MppCodingType profile_to_coding(VAProfile p) {
    switch (p) {
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:
    case VAProfileH264High10:    return MPP_VIDEO_CodingAVC;
    case VAProfileHEVCMain:
    case VAProfileHEVCMain10:    return MPP_VIDEO_CodingHEVC;
    case VAProfileVP8Version0_3: return MPP_VIDEO_CodingVP8;
    case VAProfileVP9Profile0:
    case VAProfileVP9Profile2:   return MPP_VIDEO_CodingVP9;
    case VAProfileAV1Profile0:
    case VAProfileAV1Profile1:   return MPP_VIDEO_CodingAV1;
    default:                     return MPP_VIDEO_CodingUnused;
    }
}

static int profile_idc(VAProfile p) {
    switch (p) {
    case VAProfileH264ConstrainedBaseline: return 66;
    case VAProfileH264Main:                return 77;
    case VAProfileH264High:                return 100;
    case VAProfileH264High10:              return 110;
    default:                               return 100;
    }
}

/* ── VADriverVTable implementations ──────────────────────────── */

static void av1_submit_stop(RKContext *c);   /* AV1 submit thread, see av1_put */
static bool av1_defer_ok(void);              /* AV1 deferred refresh, see av1_defer_probe */
/* MPP's deferred-refresh entry points (mpp_rkva.h, protocol 2), weak: NULL against an MPP without them */
extern RK_S32  mpp_av1d_rkva_deferred_refresh(void) __attribute__((weak));
extern MPP_RET mpp_av1d_rkva_enable(MppCtx ctx) __attribute__((weak));
#define RKVA_MPP_PROTOCOL 2
static void out_thread_start(RKContext *c, RKDriver *d);   /* output thread, see out_thread_main */
static void fence_surface_free(RKDriver *d, RKSurface *s);  /* write fence (RKVA_FENCE), see fence_attach */
static void vg_handle_close(RKDriver *d, RKSurface *s);     /* closes a vgem handle unless another surface holds it */
static void fence_ctx_close(RKContext *c, RKDriver *d);
static void out_thread_stop(RKContext *c);
/* video processing (see "video processing" below): the context and picture calls of a context that is no decoder */
static VAStatus vpp_create(RKDriver *d, VAContextID *out_id);
static VAStatus vpp_destroy(RKDriver *d, VAContextID id);
static VAStatus vpp_begin(RKDriver *d, RKVpp *v, VAContextID id, VASurfaceID target);
static VAStatus vpp_render(VADriverContextP ctx, RKVpp *v, VAContextID id, VABufferID *buffers, int n);
static VAStatus vpp_end(RKVpp *v, VAContextID id);

/* Tear an MPP decoder down without stranding its buffers.
 *
 * mpp_destroy() alone was not enough when a client abandoned a context early.
 * mpv's zero-copy attempt on the Mali-blob desktop destroys its decoder about
 * 60 ms after creating it, just after the info-change ack, with packets still
 * in flight and only two frames fetched. Each such destroy left about four full
 * decoder frame buffers (16,588,800 bytes each at 4K, dma-heap "system") and one
 * or two 2 MiB stream buffers open in the process until exit: ~70 MB per
 * attempt. A looping player exhausted the rkvdec IOMMU after ~55 attempts
 * (Pi-Desktop screensaver, 2026-10-07; mpv log + RK_VAAPI_LOG receipts).
 *
 * Reset first, so the decoder stops and gives back the pictures it holds, then
 * drain and release any frame still queued for output, then destroy.
 * decode_get_frame does not block here (MPP_SET_OUTPUT_BLOCK = 0).
 * Caller holds c->out_lock for the whole teardown, mpp_destroy included, so no
 * other thread can reach the decoder between the drain and the destroy. */
static void rk_mpp_teardown_locked(RKContext *c) {
    if (!c->mpp) return;
    if (c->mpi) {
        MppPollType nb = MPP_POLL_NON_BLOCK;      /* the output thread (stopped by now) used a blocking timeout */
        c->mpi->control(c->mpp, MPP_SET_OUTPUT_TIMEOUT, (MppParam)&nb);
        c->mpi->reset(c->mpp);
        MppFrame f = NULL;
        while (c->mpi->decode_get_frame(c->mpp, &f) == MPP_OK && f) {
            mpp_frame_deinit(&f);
            f = NULL;
        }
    }
    mpp_destroy(c->mpp);
    c->mpp = NULL;
    c->mpi = NULL;
}

static VAStatus rk_Terminate(VADriverContextP ctx) {
    LOG("Terminate: cleaning up driver");
    RKDriver *d = drv_from_ctx(ctx);
    if (!d) return VA_STATUS_SUCCESS;

    /* Stop every live context's submit and output threads first: they route frames into surfaces (and copy into
       their buffers) until stopped, so tearing surfaces down under them was a use-after-free. */
    for (int i = 0; i < MAX_CONTEXTS; i++) {
        RKContext *c = &d->contexts[i];
        pthread_mutex_lock(&c->av1_lock);
        if (c->used) { av1_submit_stop(c); out_thread_stop(c); }
        fence_ctx_close(c, d);
        pthread_mutex_unlock(&c->av1_lock);
    }

    /* destroy any leftover objects */
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (!d->surfaces[i].used) continue;
        if (d->surfaces[i].frame) mpp_frame_deinit(&d->surfaces[i].frame);
        if (d->surfaces[i].zc_frame) mpp_frame_deinit(&d->surfaces[i].zc_frame);
        if (d->surfaces[i].zc_prev)  mpp_frame_deinit(&d->surfaces[i].zc_prev);
        fence_surface_free(d, &d->surfaces[i]);
        if (d->surfaces[i].prime_fd >= 0) close(d->surfaces[i].prime_fd);
        if (d->surfaces[i].priv_buf)   mpp_buffer_put(d->surfaces[i].priv_buf);
        if (d->surfaces[i].priv_group) mpp_buffer_group_put(d->surfaces[i].priv_group);
        pthread_cond_destroy(&d->surfaces[i].cond);
        pthread_mutex_destroy(&d->surfaces[i].lock);
    }
    for (int i = 0; i < MAX_CONTEXTS; i++) {
        RKContext *c = &d->contexts[i];
        pthread_mutex_lock(&c->av1_lock);
        pthread_mutex_lock(&c->out_lock);       /* threads already stopped above */
        if (c->used) { free(c->av1_pending.tiles_buf); c->av1_pending.tiles_buf = NULL; rk_mpp_teardown_locked(c); }
        pthread_mutex_unlock(&c->out_lock); pthread_mutex_unlock(&c->av1_lock);
        pthread_mutex_destroy(&c->out_lock);   /* every slot has both, used or not */
        pthread_mutex_destroy(&c->av1_lock);
    }
    for (int i = 0; i < MAX_BUFFERS; i++) {
        /* a derived image still alive aliases MPP memory: not ours to free */
        if (d->buffers[i].used && !d->buffers[i].borrowed) free(d->buffers[i].data);
    }
    pthread_mutex_destroy(&d->buf_lock);
    pthread_mutex_destroy(&d->obj_lock);
    pthread_mutex_destroy(&d->zc_lock);
    free(d);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

/* ── video processing: who is offered it ─────────────────────────
 * VAProfileNone / VAEntrypointVideoProc (see "video processing" below) is on the menu for Chromium only, unless
 * RKVA_VPP says otherwise:
 *   unset, auto   Chromium (its GPU process or its out-of-process video decoder, recognised by command line), and a
 *                 process whose command line cannot be read at all (a sandbox that closed /proc before the driver
 *                 was loaded: it cannot be told apart, and no client known to need the old menu runs that way)
 *   1, on, yes    every client
 *   0, off, no    nobody: the menu of 5.0.0
 * Why not everybody: mpv puts its vavpp filter in front of the display for --deinterlace as soon as a driver has
 * the entrypoint, and with no deinterlacing filter behind it (there is none here) that filter passes interlaced
 * frames through untouched.  Without the entrypoint mpv falls back to its software deinterlacer, which works
 * (KI-20).  Chromium, the client the entrypoint is for, cannot decode in hardware without it from version 160 on.
 * The client is recognised once, in __vaDriverInit: Chromium's sandbox closes /proc later. */
static int g_vpp_client = -1;                   /* 1 = Chromium, 0 = another client, 2 = cannot tell */
static void vpp_client_detect(void) {
    if (__atomic_load_n(&g_vpp_client, __ATOMIC_ACQUIRE) >= 0) return;
    int r = 2;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (f) {
        char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
        for (size_t i = 0; i < n; i++) if (buf[i] == 0) buf[i] = ' ';
        buf[n] = 0;
        r = (strstr(buf, "--type=gpu-process") ||            /* Chromium / Chrome GPU process */
             strstr(buf, "--utility-sub-type=media.mojom."))   /* Chromium out-of-process video decoder */
            ? 1 : 0;
    }
    __atomic_store_n(&g_vpp_client, r, __ATOMIC_RELEASE);
}
static int vpp_mode(void) {                     /* 2 = every client, 1 = by client (RKVA_VPP unset or auto), 0 = nobody */
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RKVA_VPP");
        bool all = e && (!strcmp(e, "1") || !strcmp(e, "on") || !strcmp(e, "yes"));
        bool off = e && (!strcmp(e, "0") || !strcmp(e, "off") || !strcmp(e, "no"));
        if (e && *e && !all && !off && strcmp(e, "auto"))
            LOG("vpp: RKVA_VPP=%s is not one of auto, 1, on, yes, 0, off, no: deciding by client", e);
        v = all ? 2 : off ? 0 : 1;
    }
    return v;
}
static bool vpp_offered(void) {
    int m = vpp_mode();
    return m == 2 || (m == 1 && __atomic_load_n(&g_vpp_client, __ATOMIC_ACQUIRE) > 0);
}

static VAStatus rk_QueryConfigProfiles(VADriverContextP ctx,
                                       VAProfile *list, int *n) {
    (void)ctx;
    int i = 0;
    list[i++] = VAProfileH264ConstrainedBaseline;
    list[i++] = VAProfileH264Main;
    list[i++] = VAProfileH264High;
    list[i++] = VAProfileVP8Version0_3;
    list[i++] = VAProfileVP9Profile0;
    /* HEVC Main (8-bit): bit-exact vs software decode, displays in Firefox,
     * mpv, GStreamer and the VA-API Chromium builds. */
    list[i++] = VAProfileHEVCMain;
    /* 10-bit profiles: advertised by default since v2.1.3. They decode
     * bit-exact (NV15 -> P010 repack, "Deep Ink") and, now that the export
     * descriptor names DRM_FORMAT_GR1616 correctly, display zero-copy on the
     * stock panfork stack (mpv hwdec=vaapi, Firefox: eyeballed 2026-09-06).
     * RKVA_HIDE_10BIT=1 restores the 8-bit-only menu for a client that
     * still cannot present P010 (RKVA_ADVERTISE_ALL is kept as a no-op alias
     * so older test recipes keep working). */
    if (!getenv("RKVA_HIDE_10BIT")) {
        list[i++] = VAProfileH264High10;
        list[i++] = VAProfileHEVCMain10;
        list[i++] = VAProfileVP9Profile2;
    }
    /* AV1 Main (Profile 0, 8/10-bit): the driver re-serialises the OBU headers MPP needs from the VA
       parameters (av1.c).  RKVA_HIDE_AV1=1 hides it. */
    if (!getenv("RKVA_HIDE_AV1"))
        list[i++] = VAProfileAV1Profile0;
    /* Video processing, no codec: for the clients vpp_offered() names (Chromium 160+ needs it to decode at all). */
    if (vpp_offered())
        list[i++] = VAProfileNone;
    *n = i;
    return VA_STATUS_SUCCESS;
}

/* RT formats a profile decodes into.  RKVA_HIDE_10BIT=1 (the Firefox stopgap while the Mali blob imports R16 planes as
   integer textures) must also cover AV1, whose 8- and 10-bit streams share VAProfileAV1Profile0: with it set, every
   profile answers 8-bit only, a 10-bit request is refused at vaCreateConfig, and P010 leaves the surface attributes —
   FFmpeg/ffvpx then fails hwaccel setup for a 10-bit AV1 stream and falls back to software. */
static bool hide_10bit(void) { static int v = -1; if (v < 0) v = getenv("RKVA_HIDE_10BIT") ? 1 : 0; return v == 1; }
static unsigned rt_formats_for(VAProfile profile) {
    (void)profile;
    return hide_10bit() ? VA_RT_FORMAT_YUV420 : (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10);
}

static VAStatus rk_QueryConfigEntrypoints(VADriverContextP ctx,
                                          VAProfile profile,
                                          VAEntrypoint *list, int *n) {
    (void)ctx;
    if (profile == VAProfileNone && vpp_offered()) {
        list[0] = VAEntrypointVideoProc;
        *n = 1;
        return VA_STATUS_SUCCESS;
    }
    if (profile_to_coding(profile) == MPP_VIDEO_CodingUnused)
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    list[0] = VAEntrypointVLD;
    *n = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_GetConfigAttributes(VADriverContextP ctx,
                                       VAProfile profile,
                                       VAEntrypoint entrypoint,
                                       VAConfigAttrib *list, int n) {
    (void)ctx;
    for (int i = 0; i < n; i++) {
        LOG("GetConfigAttributes: type=%d", list[i].type);
        switch (list[i].type) {
        case VAConfigAttribRTFormat:
            list[i].value = rt_formats_for(profile);
            break;
        case VAConfigAttribDecSliceMode:        /* a decoder's attribute: video processing takes no slices */
            list[i].value = (entrypoint == VAEntrypointVideoProc && vpp_offered()) ? VA_ATTRIB_NOT_SUPPORTED : VA_DEC_SLICE_MODE_NORMAL;
            break;
        case VAConfigAttribEncryption:
            list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            break;
        default:
            LOG("GetConfigAttributes: unsupported type=%d", list[i].type);
            list[i].value = VA_ATTRIB_NOT_SUPPORTED;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_CreateConfig(VADriverContextP ctx,
                                 VAProfile profile, VAEntrypoint entrypoint,
                                 VAConfigAttrib *attribs, int n_attribs,
                                 VAConfigID *out_id) {
    RKDriver *d = drv_from_ctx(ctx);
    LOG("CreateConfig: profile=%d entrypoint=%d n_attribs=%d",
        profile, entrypoint, n_attribs);

    /* VAProfileNone has the one entrypoint VideoProc, and only for a client it is offered to; every codec has VLD */
    bool none = profile == VAProfileNone && vpp_offered();
    if (!none && profile_to_coding(profile) == MPP_VIDEO_CodingUnused) {
        LOG("CreateConfig: unsupported profile %d", profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    if (entrypoint != (none ? VAEntrypointVideoProc : VAEntrypointVLD)) {
        LOG("CreateConfig: unsupported entrypoint %d", entrypoint);
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }
    for (int i = 0; i < n_attribs && attribs; i++) {
        if (attribs[i].type == VAConfigAttribRTFormat && attribs[i].value != VA_ATTRIB_NOT_SUPPORTED &&
            (attribs[i].value & ~rt_formats_for(profile))) {
            LOG("CreateConfig: RT format 0x%x not offered for profile %d (supported 0x%x)", attribs[i].value, profile, rt_formats_for(profile));
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
    }

    pthread_mutex_lock(&d->obj_lock);
    for (unsigned i = 0; i < MAX_CONFIGS; i++) {
        if (!d->configs[i].used) {
            d->configs[i].used = true;
            d->configs[i].profile = profile;
            d->configs[i].entrypoint = entrypoint;
            pthread_mutex_unlock(&d->obj_lock);
            *out_id = CONFIG_ID_BASE + i;
            return VA_STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&d->obj_lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus rk_DestroyConfig(VADriverContextP ctx, VAConfigID id) {
    RKDriver *d = drv_from_ctx(ctx);
    pthread_mutex_lock(&d->obj_lock);
    RKConfig *c = config_by_id(d, id);
    if (c) c->used = false;
    pthread_mutex_unlock(&d->obj_lock);
    return c ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONFIG;
}

static VAStatus rk_QueryConfigAttributes(VADriverContextP ctx,
                                          VAConfigID id,
                                          VAProfile *profile,
                                          VAEntrypoint *entrypoint,
                                          VAConfigAttrib *attribs, int *n) {
    RKDriver *d = drv_from_ctx(ctx);
    RKConfig *c = config_by_id(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONFIG;
    *profile = c->profile;
    *entrypoint = c->entrypoint;

    /* Chromium reads VAConfigAttribRTFormat here to decide which internal
       formats a profile supports; finding none, it treats the profile as
       unsupported.  NOTE: it passes an UNINITIALISED int as *n
       (`int num_config_attributes;`), so *n must not be read as an input
       capacity -- always write when attribs is non-NULL.  Otherwise Chromium
       reads a zero-filled entry whose type happens to equal
       VAConfigAttribRTFormat (enum value 0) with value 0, i.e. "no formats". */
    if (attribs) {
        attribs[0].type  = VAConfigAttribRTFormat;
        attribs[0].value = rt_formats_for(c->profile);
    }
    *n = 1;
    LOG("QueryConfigAttributes: profile=%d entrypoint=%d -> RTFormat=0x%x",
        c->profile, c->entrypoint, rt_formats_for(c->profile));
    return VA_STATUS_SUCCESS;
}

/* Give a surface slot back. Its buffers, fd, mutex and cond must already be released. */
static void surface_slot_release(RKDriver *d, RKSurface *s) {
    pthread_mutex_lock(&d->obj_lock);
    memset(s, 0, sizeof(*s));
    pthread_mutex_unlock(&d->obj_lock);
}

/* ── imported surfaces ───────────────────────────────────────────
 * vaCreateSurfaces with VASurfaceAttribMemoryType = DRM_PRIME_2 (a VADRMPRIMESurfaceDescriptor) or DRM_PRIME (a
 * VASurfaceAttribExternalBuffers) asks for a surface that IS the client's dma-buf.  Until 4.0.0 the request was
 * answered with success and a private buffer: the client decoded into memory nobody displayed and kept showing its own
 * buffer's old content.  Chromium does exactly that when it re-initialises a decoder without a change of frame format
 * (YouTube switching VP9 -> AV1 at one resolution): it destroys its VA surfaces, keeps its frame pool and imports each
 * pooled dma-buf as a new surface (VaapiVideoDecoder::CreateSurface -> CreateVASurfaceForPixmap, DRM_PRIME for a driver
 * it does not know by name).  Picture frozen on the last frames of the old stream, sound running, twice the buffers.
 *
 * What an imported surface is here:
 *  - priv_buf = the client's buffer (mpp_buffer_import: MPP takes its own dup of the fd and maps it), prime_fd = our
 *    dup.  The client's fd is never closed and never kept: the client may close it at once, the buffer lives while the
 *    surface does and DestroySurfaces drops exactly these two references.
 *  - The layout is the client's: hstride = pitch in samples, vstride = chroma offset / pitch.  The decode copy
 *    (rk_copy_into_surface) already re-strides every picture into the surface's own layout, 8-bit rows as they are and
 *    10-bit NV15 repacked to P010 (RGA3 when the pitch suits it, the CPU otherwise), so pictures land in the client's
 *    buffer with no new copy code.  The copy needs luma at byte 0, both planes at one pitch and chroma at a whole
 *    number of rows: any other description is refused, as are a fourcc other than NV12/P010, a modifier other than
 *    linear, planes spread over several objects, a pitch narrower than the picture, a buffer too small for the
 *    picture, a read-only fd and a fd that is no dma-buf.  Never a silent private buffer again.
 *  - A picture larger than the buffer (codecs that change size inside one context) is cropped to what fits
 *    (imp_rows / hstride); AV1 refuses such a picture for an importer before it is decoded (do_av1_decode_locked).
 *  - Zero-copy never applies (assign_mpp_frame): the client samples its own buffer, so holding MPP's frame instead of
 *    copying would freeze it again.  surface_grow never applies: the buffer is not ours to replace.
 *  - pre_exported is set: the client holds the buffer and reads it outside VA, whenever it likes.  That is the
 *    importer case of the AV1 pacing (RKContext.importer, av1_pace), so a decoder re-created over imported surfaces
 *    gets the start window and the early forcing like a decoder whose surfaces were exported before decoding.
 *  - CPU writes into it are bracketed with DMA_BUF_IOCTL_SYNC: the buffer may come from a cached heap or a GPU
 *    allocator, where a write without it need not be visible to the device that reads it.
 */
#include <linux/dma-buf.h>
#include "import.h"       /* RkImport and the descriptor checks: rk_import_from_prime2 / _from_extbuf / _layout / _need */

/* Back a claimed surface slot with the client's dma-buf (layout already checked by rk_import_layout).  On failure
   nothing is left open and the slot is untouched. */
static VAStatus surface_import(RKSurface *surf, const RkImport *im, int hs, int vs, unsigned height) {
    int fd = fcntl(im->fd, F_DUPFD_CLOEXEC, 3);    /* our own reference; 3: MPP asserts on fd 0 */
    if (fd < 0) {
        LOG("CreateSurfaces: import refused: fd %d cannot be duplicated (errno %d)", im->fd, errno);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VAStatus st = VA_STATUS_SUCCESS;
    /* anything but a dma-buf is not DRM PRIME memory.  A dma-buf lives on the dma-buf filesystem (fstatfs, Linux
       5.3+), which answers without touching the buffer; the sync ioctl, the older probe, would wait for its write
       fences, ours included, when the client re-imports a buffer we still fence.  Kernels before 5.3: the sync ioctl. */
    struct statfs sfs;
    struct dma_buf_sync probe = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    bool is_dmabuf = fstatfs(fd, &sfs) == 0 && sfs.f_type == DMA_BUF_MAGIC;
    if (!is_dmabuf && ioctl(fd, DMA_BUF_IOCTL_SYNC, &probe) == 0) {
        is_dmabuf = true;
        probe.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        ioctl(fd, DMA_BUF_IOCTL_SYNC, &probe);
    }
    off_t end = -1;
    if (!is_dmabuf) {
        LOG("CreateSurfaces: import refused: fd %d is not a dma-buf (errno %d)", im->fd, errno);
        st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    } else {
        end = lseek(fd, 0, SEEK_END);
    }
    uint64_t real = end > 0 ? (uint64_t)end : im->size;            /* what gets mapped */
    uint64_t usable = (im->size && im->size < real) ? im->size : real;
    if (st == VA_STATUS_SUCCESS && usable < rk_import_need(im, height)) {
        LOG("CreateSurfaces: import refused: the buffer has %llu bytes, the picture needs %llu",
            (unsigned long long)usable, (unsigned long long)rk_import_need(im, height));
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (st == VA_STATUS_SUCCESS && (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDWR) {
        LOG("CreateSurfaces: import refused: fd %d is not open for writing, the decoder could not fill it", im->fd);
        st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    MppBuffer buf = NULL;
    if (st == VA_STATUS_SUCCESS) {
        MppBufferInfo info;
        memset(&info, 0, sizeof info);
        info.type = MPP_BUFFER_TYPE_DRM;           /* the allocator the surfaces' own buffers use; its import dups the fd */
        info.fd   = fd;
        info.size = (size_t)real;
        if (mpp_buffer_import(&buf, &info) != MPP_OK || !buf) {
            LOG("CreateSurfaces: import FAILED: MPP could not take fd %d (%llu bytes)", im->fd, (unsigned long long)real);
            buf = NULL;
            st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        } else if (!mpp_buffer_get_ptr(buf)) {     /* map it now: a copy must never find it unmappable */
            LOG("CreateSurfaces: import refused: fd %d cannot be mapped", im->fd);
            st = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
    }
    if (st != VA_STATUS_SUCCESS) {
        if (buf) mpp_buffer_put(buf);
        close(fd);
        return st;
    }
    uint64_t rows = (usable - im->uv_offset) / im->pitch * 2;      /* two picture rows per chroma row that fits */
    surf->priv_group   = NULL;
    surf->priv_buf     = buf;
    surf->prime_fd     = fd;
    surf->hstride      = hs;
    surf->vstride      = vs;
    surf->rt_10bit     = im->ten;
    surf->imported     = true;
    surf->pre_exported = true;                     /* the client reads it outside VA: an importer for the AV1 pacing */
    surf->imp_rows     = rows < (uint64_t)vs ? (int)rows : vs;
    surf->imp_size     = (size_t)usable;
    return VA_STATUS_SUCCESS;
}

/* CPU access to a client's buffer, around the decode copy (see the notes above). */
static void import_cpu_access(int fd, bool begin) {
    struct dma_buf_sync s = { .flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_WRITE };
    if (fd >= 0) ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

/* ── write fence on the client's buffer (RKVA_FENCE) ─────────────────
 * The race this closes (KI-16): the output thread copies the picture into a buffer
 * the client holds (an imported surface, or a placeholder it exported before decoding into it) AFTER vaEndPicture
 * returned (the AV1 pacing lets two pictures stay unfinished; measured in Chrome: the newest picture unfinished at
 * hand-out for 51-62 % of pictures, p99 50-66 ms).  Chromium never waits on a picture; its GL samples the buffer when
 * it composites, and on Mesa Panthor the GPU job waits only on dma-buf WRITE fences that are on the buffer at submit.
 * Nothing put one there, so a late copy showed as a lower band of the previous picture.
 *
 * With the fence on, the driver puts one there: before the picture goes to MPP (so before EndPicture returns) a vgem
 * fence is attached to the buffer as a WRITE fence (the buffer PRIME-imported into the vgem node, then
 * DRM_IOCTL_VGEM_FENCE_ATTACH), and the output thread signals it once the copy is in the buffer.  Every GPU user of
 * the buffer (Chromium's GL, the compositor, VOP2 scan-out) then waits GPU-side; no VA call, no client change.  First
 * board run (2026-12-03, Chrome 158, 4K@120, YouTube AV1): stale-band flashes 267 -> 43 at no frame cost.
 *
 * Rules:
 *  - vgem attaches a WRITE fence only while NO fence on the buffer is unsignalled (readers included; -EBUSY otherwise,
 *    6.1 vgem_fence.c:154-159).  A successful attach is therefore the proof that the buffer was quiescent, and GPU
 *    readers submitted afterwards wait for us.  So a fenced copy waits for nothing: no DMA_BUF_IOCTL_SYNC START (it
 *    would wait on our own fence: self-deadlock) and no RGA in-fence.  SYNC END still runs (cache maintenance, no wait).
 *  - -EBUSY (0.6-0.8 % of pictures in Chrome: GPU jobs still read the buffer's previous picture when the client hands
 *    the surface back for decoding; unfenced, about 1 in 5 of them flashed, most of what build 2 left): the fence goes
 *    on through the dma-buf's sync-file interface instead (fence_attach_sf: snapshot the readers, attach as a READ
 *    fence, which vgem allows while only readers are pending, then export everything and import it back as WRITE
 *    fences).  GPU jobs submitted from then on wait for the copy; the copy waits for the snapshot's readers only.
 *    Those were submitted before our fence existed, so none of them can wait on a fence this output thread signals
 *    later: no cycle (the bound below stays as a safety net, counted as fence_sfcut).  If that path fails too (no
 *    sync-file ioctls, a pending WRITE fence) the picture takes an unfenced copy, counted and logged per picture.
 *  - An UNFENCED copy into a client's buffer still has to wait for the buffer's GPU readers, but never unbounded: a
 *    reader may itself be waiting on one of our fences on another buffer, which only this output thread signals, after
 *    this copy -- a cycle, measured as a 10 s stall until vgem's own expiry.  In fence mode (AV1, output thread
 *    running) the wait is a poll() for
 *    POLLOUT with a limit (FENCE_READER_MS); past it every pending fence of the decoder is released (a possible stale
 *    flash each, counted as fence_cycle) and the write goes on.
 *  - Fences are released on every exit: copy done (whatever it wrote), the surface re-targeted (the gen bump in
 *    BeginPicture, or in do_av1_decode_locked for a film-grain display surface), nothing coming for the picture
 *    (av1_refuse, a hidden picture without output, a failed submit), surface or context destroyed, vaTerminate, and a
 *    watchdog from the output thread (FENCE_LATE_MS; vgem's own expiry is 10 s).  The release after a copy checks that
 *    the fence is still the one attached for THAT picture.
 *  - Film grain: the picture lands on the display surface (p->out_surface), so that is the surface fenced.
 *  - One vgem fd per decoder (RKContext.vg_fd1): vgem never frees a signalled fence's id slot while the fd lives, so
 *    the fd is closed with the decoder and re-opened after FENCE_ROTATE fences at a moment with none pending.  GEM
 *    handles belong to an fd (epoch); a surface re-imports its buffer when the epoch or the buffer changed.
 *  - vgem must be loaded before the client starts (Chromium's GPU sandbox enumerates /dev/dri/renderD* at start) and
 *    is found by driver name, never by node number.  Never rmmod it while a buffer that carried a fence is alive.
 *  - On for an AV1 decoder whose output thread runs, wherever a vgem render node exists (RKVA_FENCE unset, auto, vgem,
 *    1, on or yes; off, 0 or no, and anything else, turn it off); decided once per decoder (fence_on); only surfaces
 *    whose buffer the client holds. */
#include <drm/drm.h>       /* the kernel's uapi copy (linux-libc-dev): GEM close, PRIME import, version */
#include <poll.h>
struct rk_vgem_fence_attach { __u32 handle; __u32 flags; __u32 out_fence; __u32 pad; };
struct rk_vgem_fence_signal { __u32 fence; __u32 flags; };
#define RK_VGEM_FENCE_WRITE 0x1
#define RK_IOCTL_VGEM_FENCE_ATTACH DRM_IOWR(DRM_COMMAND_BASE + 0x1, struct rk_vgem_fence_attach)
#define RK_IOCTL_VGEM_FENCE_SIGNAL DRM_IOW (DRM_COMMAND_BASE + 0x2, struct rk_vgem_fence_signal)
static int fence_mode(void) {                   /* 1 = use vgem where its node exists (RKVA_FENCE unset, auto, vgem, 1, on, yes), 0 = off */
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RKVA_FENCE");
        bool on  = e && (!strcmp(e, "auto") || !strcmp(e, "vgem") || !strcmp(e, "1") || !strcmp(e, "on") || !strcmp(e, "yes"));
        bool off = e && (!strcmp(e, "off") || !strcmp(e, "0") || !strcmp(e, "no"));
        v = !e || !*e ? FENCE_DEFAULT : on ? 1 : 0;
        if (e && *e && !on && !off)
            LOG("fence: RKVA_FENCE=%s is not one of auto, vgem, 1, on, yes, off, 0, no: fences off", e);
    }
    return v;
}
static char vgem_path[32];                      /* the vgem render node, found once by driver name ("" = none) */
static bool vgem_present;
static pthread_once_t vgem_once = PTHREAD_ONCE_INIT;
static void vgem_find(void) {
    for (int i = 128; i < 192; i++) {           /* render nodes: the only /dev/dri nodes a GPU sandbox lets through */
        char path[32]; snprintf(path, sizeof path, "/dev/dri/renderD%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char name[16] = {0};
        struct drm_version v = { .name_len = sizeof name - 1, .name = name };
        bool hit = ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && !strcmp(name, "vgem");
        close(fd);
        if (hit) {
            snprintf(vgem_path, sizeof vgem_path, "%s", path); vgem_present = true;
            LOG("fence: vgem at %s: write fences on the client's buffers", path);
            return;
        }
    }
    const char *e = getenv("RKVA_FENCE");
    LOG("fence: RKVA_FENCE=%s but no vgem render node (modprobe vgem before the client starts): fences off", e ? e : "");
}
static bool fence_live(void) { if (!fence_mode()) return false; pthread_once(&vgem_once, vgem_find); return vgem_present; }
static VAContextID ctx_id_of(RKDriver *d, RKContext *c) { return (VAContextID)(CONTEXT_ID_BASE + (unsigned)(c - d->contexts)); }
/* Signal and forget the fence pending on s, if any.  s->lock held. */
static void fence_signal_locked(RKSurface *s, const char *why) {
    if (s->vg_snap1) { close(s->vg_snap1 - 1); s->vg_snap1 = 0; }   /* the readers its copy would have waited for */
    if (!s->vg_fence) return;
    struct rk_vgem_fence_signal sg = { .fence = s->vg_fence };
    if (ioctl(s->vg_sigfd1 - 1, RK_IOCTL_VGEM_FENCE_SIGNAL, &sg) != 0)
        LOG("fence: signal of fence %u (surface gen %u) failed: %s", s->vg_fence, s->vg_gen, strerror(errno));
    else if (why) LOG("fence: fence %u signalled: %s (%lld us after attach)", s->vg_fence, why, rk_now_us() - s->vg_t0);
    s->vg_fence = 0;
}
/* Release surface sid's fence only if it still guards the picture of generation gen: nothing will come out for it. */
static void fence_signal_gen(RKDriver *d, VASurfaceID sid, uint32_t gen, const char *why) {
    RKSurface *s = surface_by_id(d, sid);
    if (!s || !s->vg_fence) return;
    pthread_mutex_lock(&s->lock);
    if (s->vg_fence && s->vg_gen == gen) fence_signal_locked(s, why);
    pthread_mutex_unlock(&s->lock);
}
/* Any fence of this decoder still pending?  Read without locks, from the decoder's own thread: it is the only thread
   that attaches, and the output thread only clears, so a zero seen here stays zero until this thread attaches. */
static bool fence_ctx_pending(RKDriver *d, VAContextID cid) {
    for (int i = 0; i < MAX_SURFACES; i++)
        if (d->surfaces[i].used && d->surfaces[i].vg_fence && d->surfaces[i].ctx_id == cid) return true;
    return false;
}
static unsigned vg_epoch_next;                  /* every vgem fd opened gets its own epoch */
/* The decoder's vgem fd: opened on first use, re-opened after FENCE_ROTATE fences at a moment with none pending (the
   old fd's dead id slots go with it; the surfaces' handles of that epoch are gone, they re-import).  -1 = no vgem. */
static int fence_ctx_fd(RKContext *c, RKDriver *d, VAContextID cid) {
    if (!fence_live()) return -1;
    /* Rotation: the old fd goes the way fence_ctx_close takes it (its surfaces' handles forgotten under their locks,
       then the fd closed), under out_lock like every surface teardown, so a DestroySurfaces cannot GEM_CLOSE a handle
       of that fd while it closes.  trylock: never make the decoder wait for a copy; the next picture tries again. */
    if (c->vg_fd1 && c->vg_attached >= FENCE_ROTATE && !fence_ctx_pending(d, cid) &&
        pthread_mutex_trylock(&c->out_lock) == 0) {
        int nfd = open(vgem_path, O_RDWR | O_CLOEXEC);   /* the new fd first: if it fails, keep the old one */
        if (nfd >= 0) {
            unsigned n = c->vg_attached;
            fence_ctx_close(c, d);
            c->vg_fd1 = nfd + 1; c->vg_epoch = __atomic_add_fetch(&vg_epoch_next, 1, __ATOMIC_RELAXED); c->vg_attached = 0;
            LOG("fence: context 0x%x: vgem fd re-opened after %u fences", cid, n);
        }
        pthread_mutex_unlock(&c->out_lock);
    }
    if (!c->vg_fd1) {
        if (c->vg_open_failed) return -1;
        int fd = open(vgem_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            c->vg_open_failed = true;
            LOG("fence: context 0x%x: cannot open %s: %s -- fences off for this decoder", cid, vgem_path, strerror(errno));
            return -1;
        }
        c->vg_fd1 = fd + 1; c->vg_epoch = __atomic_add_fetch(&vg_epoch_next, 1, __ATOMIC_RELAXED); c->vg_attached = 0;
    }
    return c->vg_fd1 - 1;
}
/* The direct attach was refused -EBUSY: GPU jobs still read the buffer (the client compositing the picture it held
   before handing the surface back).  Put our fence there through the dma-buf's sync-file interface (Linux 6.0+):
   1. export the fences on the buffer now: the readers the copy will wait for (and only those);
   2. attach our vgem fence as a READ fence: vgem checks only for pending WRITE fences then (dma_resv_usage_rw);
   3. export everything on the buffer (those readers and ours) and import it back as WRITE fences, so every GPU job
      submitted from now on waits for our fence (and for the readers, which finish anyway).
   Between 1 and 3 a new reader could slip in unseen: microseconds, as with any userspace implicit sync.
   s->lock held, from the decoder's thread.  false = not fenced (the picture takes the unfenced path). */
static int sf_state = -1;                       /* the kernel's dma-buf sync-file ioctls: -1 not tried, 1 there, 0 missing */
static unsigned sf_errlog;
static bool fence_attach_sf(RKContext *c, RKSurface *s, int vfd, VASurfaceID sid) {
    if (!sf_state) return false;
    struct dma_buf_export_sync_file snap = { .flags = DMA_BUF_SYNC_WRITE, .fd = -1 };
    if (ioctl(s->prime_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &snap) != 0) {
        if (errno == ENOTTY) {
            sf_state = 0;
            LOG("fence: this kernel has no dma-buf sync-file ioctls (Linux 6.0+): a buffer GPU jobs still read stays unfenced");
        } else if (sf_errlog++ < 3) LOG("fence: surface=0x%x: sync-file export failed: %s", (unsigned)sid, strerror(errno));
        return false;
    }
    sf_state = 1;
    struct rk_vgem_fence_attach at = { .handle = s->vg_handle, .flags = 0 };      /* READ */
    if (ioctl(vfd, RK_IOCTL_VGEM_FENCE_ATTACH, &at) != 0) {    /* EBUSY: a WRITE fence is pending on the buffer */
        if (errno != EBUSY && sf_errlog++ < 3) LOG("fence: surface=0x%x: READ attach failed: %s", (unsigned)sid, strerror(errno));
        close(snap.fd);
        return false;
    }
    struct dma_buf_export_sync_file all = { .flags = DMA_BUF_SYNC_WRITE, .fd = -1 };
    bool ok = ioctl(s->prime_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &all) == 0;
    int e = errno;
    if (ok) {
        struct dma_buf_import_sync_file im = { .flags = DMA_BUF_SYNC_WRITE, .fd = all.fd };
        ok = ioctl(s->prime_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &im) == 0;
        e = errno;
        close(all.fd);
    }
    if (!ok) {
        struct rk_vgem_fence_signal sg = { .fence = at.out_fence };
        ioctl(vfd, RK_IOCTL_VGEM_FENCE_SIGNAL, &sg);
        close(snap.fd);
        if (e == ENOTTY) sf_state = 0;
        c->vg_attached++;                        /* the READ fence used an id on this fd all the same (rotation count) */
        if (sf_errlog++ < 3) LOG("fence: surface=0x%x: sync-file import failed: %s", (unsigned)sid, strerror(e));
        return false;
    }
    s->vg_fence = at.out_fence; s->vg_sigfd1 = vfd + 1; s->vg_gen = s->gen; s->vg_t0 = rk_now_us(); s->vg_busy = false;
    s->vg_snap1 = snap.fd + 1;
    c->fence_ok++; c->fence_sf++; c->vg_attached++;
    return true;
}
/* Attach a write fence to surface sid's buffer for the picture about to be decoded into it.  Called before the picture
   goes to MPP, so no output can land before the fence is on the buffer.  Only for a buffer the client holds: an
   imported surface, or a placeholder the client exported before decoding into it (pre_exported). */
static void fence_attach(RKContext *c, RKDriver *d, VAContextID cid, VASurfaceID sid) {
    if (!c->fence_on) return;                    /* AV1 with its output thread (it signals, its watchdog backs it up)
                                                    and vgem present, decided at CreateContext */
    RKSurface *s = surface_by_id(d, sid);
    if (!s || !(s->imported || s->pre_exported) || s->prime_fd < 0) return;
    int vfd = fence_ctx_fd(c, d, cid);
    if (vfd < 0) return;
    pthread_mutex_lock(&s->lock);
    if (s->vg_bad) { pthread_mutex_unlock(&s->lock); return; }
    fence_signal_locked(s, "replaced before its picture was submitted");   /* should not happen: the gen bump released it */
    if (s->vg_handle && (s->vg_epoch != c->vg_epoch || s->vg_prime_fd != s->prime_fd)) {
        /* another buffer behind the surface (surface_grow), or a handle on another decoder's fd: close it where it
           lives (unless another surface still holds it).  That fd is open: every close of a vgem fd forgets its
           handles first (fence_ctx_close). */
        vg_handle_close(d, s);
    }
    if (!s->vg_handle) {
        struct drm_prime_handle ph = { .fd = s->prime_fd };
        if (ioctl(vfd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) != 0) {
            int e = errno;                       /* PRIME import allocates no fd; ENOMEM may pass, and EINTR (the
                                                    exporter's reservation lock, e.g. Panthor's pin, is interruptible) */
            bool again = (e == ENOMEM || e == EINTR) && ++s->vg_tries < FENCE_IMPORT_TRIES;
            if (!again) s->vg_bad = true;
            c->fence_err++;
            LOG("fence: surface=0x%x: vgem cannot import the client's buffer (fd %d): %s -- %s", (unsigned)sid,
                s->prime_fd, strerror(e), again ? "this picture unfenced" : "no fences on this surface");
            pthread_mutex_unlock(&s->lock);
            return;
        }
        /* vgem gives one handle per (fd, buffer): two live surfaces of one decoder on the same dma-buf share it;
           vg_handle_close skips the close while another surface holds it.  (Not ordered against a concurrent import
           of the same buffer by another thread; Chromium imports each buffer once per pool.) */
        s->vg_handle = ph.handle; s->vg_hfd1 = vfd + 1; s->vg_epoch = c->vg_epoch; s->vg_prime_fd = s->prime_fd;
        s->vg_tries = 0;                         /* the tries count failures in a row */
    }
    struct rk_vgem_fence_attach at = { .handle = s->vg_handle, .flags = RK_VGEM_FENCE_WRITE };
    if (ioctl(vfd, RK_IOCTL_VGEM_FENCE_ATTACH, &at) == 0) {
        s->vg_fence = at.out_fence; s->vg_sigfd1 = vfd + 1; s->vg_gen = s->gen; s->vg_t0 = rk_now_us(); s->vg_busy = false;
        c->fence_ok++; c->vg_attached++;
    } else if (errno == EBUSY) {                 /* GPU jobs still read the buffer: fence it through a sync file */
        if (fence_attach_sf(c, s, vfd, sid))
            LOG("fence: surface=0x%x gen %u busy (a GPU job still holds the buffer): picture %u fenced through a sync file", (unsigned)sid, s->gen, c->pace_n);
        else {
            c->fence_busy++; s->vg_busy = true;  /* this picture takes the unfenced path */
            LOG("fence: surface=0x%x gen %u busy (a GPU job still holds the buffer): picture %u unfenced", (unsigned)sid, s->gen, c->pace_n);
        }
    } else {
        c->fence_err++;
        if (c->fence_err <= 3) LOG("fence: surface=0x%x attach failed: %s", (unsigned)sid, strerror(errno));
    }
    pthread_mutex_unlock(&s->lock);
    if (c->fence_ok + c->fence_busy + c->fence_err >= FENCE_SUMMARY) {
        LOG("fence: context 0x%x: %u fences attached, %u busy (unfenced), %u failed, %u released late by the watchdog, %u reader waits broken, %u busy fenced through a sync file, %u of their reader waits cut short",
            cid, c->fence_ok, c->fence_busy, c->fence_err, c->fence_late, c->fence_cycle, c->fence_sf, c->fence_sfcut);
        c->fence_ok = c->fence_busy = c->fence_err = c->fence_late = c->fence_cycle = c->fence_sf = c->fence_sfcut = 0;
    }
}
/* Watchdog, from the output thread: release a fence whose picture produced no output within FENCE_LATE_MS (a decode
   MPP dropped; a hidden picture without output is released at submit).  vgem would release it itself after 10 s. */
static void fence_sweep(RKContext *c, RKDriver *d, VAContextID cid) {
    long long now = rk_now_us();
    for (int i = 0; i < MAX_SURFACES; i++) {
        RKSurface *s = &d->surfaces[i];
        if (!s->used || !s->vg_fence || s->ctx_id != cid) continue;
        pthread_mutex_lock(&s->lock);
        if (s->vg_fence && now - s->vg_t0 > FENCE_LATE_MS * 1000LL) {
            c->fence_late++;
            fence_signal_locked(s, c->fence_late <= 5 ? "watchdog: no output for its picture" : NULL);
        }
        pthread_mutex_unlock(&s->lock);
    }
}
/* Break a cycle (see the rules above): release every pending fence of this decoder.  From the output thread, under
   out_lock. */
static void fence_release_all(RKContext *c, RKDriver *d, VAContextID cid) {
    c->fence_cycle++;
    unsigned n = 0;
    for (int i = 0; i < MAX_SURFACES; i++) {
        RKSurface *s = &d->surfaces[i];
        if (!s->used || !s->vg_fence || s->ctx_id != cid) continue;
        pthread_mutex_lock(&s->lock);
        if (s->vg_fence) { fence_signal_locked(s, NULL); n++; }
        pthread_mutex_unlock(&s->lock);
    }
    if (c->fence_cycle <= 5 || c->fence_cycle % 100 == 0)
        LOG("fence: context 0x%x: a GPU reader of a buffer this thread must write did not finish in %d ms: %u pending fences released to break the cycle (%u so far)",
            cid, FENCE_READER_MS, n, c->fence_cycle);
}
/* Every fence on the dma-buf signalled, as a writer sees it (POLLOUT).  false = still busy after ms. */
static bool dmabuf_idle_wait(int fd, int ms) {
    struct pollfd pf = { .fd = fd, .events = POLLOUT };
    int r = poll(&pf, 1, ms);
    return r > 0 && (pf.revents & POLLOUT);
}
/* A sync_file signalled (POLLIN).  false = not after ms. */
static bool sync_file_wait(int fd, int ms) {
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    int r = poll(&pf, 1, ms);
    return r > 0 && (pf.revents & POLLIN);
}
/* Another live surface holding the same GEM handle on the same fd: vgem gives one handle per (fd, buffer), so a
   client with two surfaces on one dma-buf shares it, and the first GEM_CLOSE would take it from the other (DRM then
   hands the number to the next import).  Read without the other surfaces' locks (surfaces have no lock order among
   themselves); a missed close only leaves the handle to its fd's close. */
static bool vg_handle_shared(RKDriver *d, const RKSurface *s) {
    for (int i = 0; i < MAX_SURFACES; i++) {
        const RKSurface *o = &d->surfaces[i];
        if (o != s && o->used && o->vg_handle == s->vg_handle && o->vg_hfd1 == s->vg_hfd1 && o->vg_epoch == s->vg_epoch)
            return true;
    }
    return false;
}
static void vg_handle_close(RKDriver *d, RKSurface *s) {
    if (!vg_handle_shared(d, s)) { struct drm_gem_close gc = { .handle = s->vg_handle }; ioctl(s->vg_hfd1 - 1, DRM_IOCTL_GEM_CLOSE, &gc); }
    s->vg_handle = 0;
}
/* The surface goes away: release its fence and its vgem handle (both on fds that are still open: a decoder closes
   its fd only after fence_ctx_close has cleared them from its surfaces).  Called with s->lock held (DestroySurfaces),
   or at teardown with every thread stopped. */
static void fence_surface_free(RKDriver *d, RKSurface *s) {
    if (s->vg_snap1)  { close(s->vg_snap1 - 1); s->vg_snap1 = 0; }
    if (s->vg_fence)  { struct rk_vgem_fence_signal sg = { .fence = s->vg_fence };  ioctl(s->vg_sigfd1 - 1, RK_IOCTL_VGEM_FENCE_SIGNAL, &sg); s->vg_fence = 0; }
    if (s->vg_handle) vg_handle_close(d, s);
}
/* The decoder goes away (DestroyContext, Terminate): release its pending fences, forget the handles that live on its fd
   (they die with it), close the fd.  Caller holds out_lock, or is tearing the driver down. */
static void fence_ctx_close(RKContext *c, RKDriver *d) {
    if (!c->vg_fd1) return;
    int fd = c->vg_fd1 - 1;
    for (int i = 0; i < MAX_SURFACES; i++) {
        RKSurface *s = &d->surfaces[i];
        if (!s->used || s->vg_epoch != c->vg_epoch) continue;
        pthread_mutex_lock(&s->lock);
        if (s->vg_epoch == c->vg_epoch) {
            if (s->vg_fence) fence_signal_locked(s, NULL);
            s->vg_handle = 0;
        }
        pthread_mutex_unlock(&s->lock);
    }
    close(fd); c->vg_fd1 = 0;
}

/* vaCreateSurfaces failed part way: give back the surfaces it had made (buffers before the slot is zeroed). */
static void surfaces_rollback(RKDriver *d, const VASurfaceID *ids, int n) {
    for (int j = 0; j < n; j++) {
        RKSurface *rb = &d->surfaces[ids[j] - SURFACE_ID_BASE];
        if (rb->prime_fd >= 0) close(rb->prime_fd);
        if (rb->priv_buf)   mpp_buffer_put(rb->priv_buf);
        if (rb->priv_group) mpp_buffer_group_put(rb->priv_group);
        pthread_mutex_destroy(&rb->lock);
        pthread_cond_destroy(&rb->cond);
        surface_slot_release(d, rb);
    }
}

/* vaCreateSurfaces (old API, redirected).  imports: NULL to allocate each surface's buffer here; otherwise one
   client buffer per surface, already checked by rk_import_layout against this width and height. */
static VAStatus create_surfaces_impl(VADriverContextP ctx,
                                     int width, int height, bool rt_10bit,
                                     int n, VASurfaceID *ids, const RkImport *imports) {
    RKDriver *d = drv_from_ctx(ctx);

    int allocated = 0;
    for (int s = 0; s < n; s++) {
        unsigned i;
        pthread_mutex_lock(&d->obj_lock);   /* find and mark in one step (see obj_lock) */
        for (i = 0; i < MAX_SURFACES; i++) {
            if (!d->surfaces[i].used) break;
        }
        if (i < MAX_SURFACES) {
            memset(&d->surfaces[i], 0, sizeof(RKSurface));
            d->surfaces[i].used = true;
        }
        pthread_mutex_unlock(&d->obj_lock);
        if (i == MAX_SURFACES) {
            LOG("CreateSurfaces: POOL EXHAUSTED — client asked for surface #%d "
                "while %d are live (MAX_SURFACES=%d); returning "
                "VA_STATUS_ERROR_ALLOCATION_FAILED", s + 1, (int)MAX_SURFACES, (int)MAX_SURFACES);
            surfaces_rollback(d, ids, allocated);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        RKSurface *surf = &d->surfaces[i];     /* claimed and zeroed above */
        surf->width    = width;
        surf->height   = height;
        surf->rt_10bit = rt_10bit;
        surf->prime_fd = -1;

        if (imports) {
            /* The client's own dma-buf is the surface (see "imported surfaces" above): no placeholder. */
            int ihs = 0, ivs = 0;
            char why[RK_IMPORT_WHY] = "";
            VAStatus ist = rk_import_layout(&imports[s], (unsigned)width, (unsigned)height, &ihs, &ivs, why);
            if (ist != VA_STATUS_SUCCESS) LOG("CreateSurfaces: import refused: %s", why);
            else ist = surface_import(surf, &imports[s], ihs, ivs, (unsigned)height);
            if (ist != VA_STATUS_SUCCESS) {
                /* all or nothing, as for an allocation failure below: give back the surfaces made so far */
                surfaces_rollback(d, ids, allocated);
                surface_slot_release(d, surf);
                return ist;
            }
            LOG("CreateSurfaces: surface %ux%u imported from client fd=%d: prime_fd=%d %s pitch=%u chroma at %u (stride %dx%d), %zu bytes usable, %d rows",
                (unsigned)width, (unsigned)height, imports[s].fd, surf->prime_fd, surf->rt_10bit ? "P010" : "NV12",
                imports[s].pitch, imports[s].uv_offset, surf->hstride, surf->vstride, surf->imp_size, surf->imp_rows);
        } else
        /* Pre-allocate placeholder DMA-BUF so ExportSurfaceHandle succeeds
         * before any decode (e.g. Firefox's DMABUF capability probe). */
        {
            /* the rest of the driver does the layout arithmetic in int (as rk_import_layout checks for an import) */
            bool sane = width > 0 && height > 0 && width <= INT_MAX - 63 && height <= INT_MAX - 15;
            unsigned hs = sane ? ((unsigned)width  + 63u) & ~63u : 0;
            unsigned vs = sane ? ((unsigned)height + 15u) & ~15u : 0;
            size_t   size = (uint64_t)hs * vs * 3 <= (uint64_t)INT_MAX ? (size_t)hs * vs * 3 : 0;
            MppBufferGroup grp = NULL;
            MppBuffer      buf = NULL;
            int dup_fd = -1;
            if (size && mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM) == MPP_OK &&
                mpp_buffer_get(grp, &buf, size) == MPP_OK) {
                int raw_fd = mpp_buffer_get_fd(buf);
                dup_fd = raw_fd > 0 ? fcntl(raw_fd, F_DUPFD_CLOEXEC, 3) : -1;
                if (dup_fd < 0) LOG("CreateSurfaces: no fd for the placeholder (MPP's fd %d, errno %d)", raw_fd, errno);
            }
            if (dup_fd >= 0) {
                surf->priv_group = grp;
                surf->priv_buf   = buf;
                surf->prime_fd   = dup_fd;
                surf->hstride    = (int)hs;
                surf->vstride    = (int)vs;
                LOG("CreateSurfaces: surface %ux%u placeholder prime_fd=%d rt10=%d",
                    (unsigned)width, (unsigned)height, surf->prime_fd, rt_10bit);
            } else {
                if (buf) mpp_buffer_put(buf);
                if (grp) mpp_buffer_group_put(grp);
                /* No buffer means no decode target and no export: fail the
                 * whole request cleanly so the client falls back (software
                 * decode) instead of driving a half-built pool into
                 * corruption. Typical cause: DRM IOMMU I/O-virtual space
                 * exhausted by too many large surfaces (dmesg:
                 * rockchip_gem_iommu_map ENOSPC). */
                LOG("CreateSurfaces: placeholder alloc FAILED for surface #%d "
                    "(%dx%d, layout %ux%u) — returning VA_STATUS_ERROR_ALLOCATION_FAILED",
                    s + 1, width, height, hs, vs);
                surfaces_rollback(d, ids, allocated);
                surface_slot_release(d, surf);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
        }

        pthread_mutex_init(&surf->lock, NULL);
        pthread_cond_init(&surf->cond, NULL);
        ids[s] = SURFACE_ID_BASE + i;
        allocated++;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_DestroySurfaces(VADriverContextP ctx,
                                    VASurfaceID *list, int n) {
    LOG("DestroySurfaces: n=%d", n);
    RKDriver *d = drv_from_ctx(ctx);
    for (int i = 0; i < n; i++) {
        RKSurface *s = surface_by_id(d, list[i]);
        if (!s) continue;
        /* The decoder that last rendered into this surface routes its frames asynchronously now (output thread,
           AV1 submit thread), always under its out_lock: hold that lock across the teardown so no frame is routed
           into a surface being destroyed.  Afterwards surface_by_id() no longer finds it and such a frame is dropped. */
        pthread_mutex_lock(&s->lock);
        s->dying = true;                         /* waiters leave; destroy cond and lock only once they are out */
        pthread_cond_broadcast(&s->cond);
        while (s->waiters > 0) pthread_cond_wait(&s->cond, &s->lock);
        VAContextID cid = s->ctx_id;
        MppFrame za, zb;
        zc_verdict_locked(d, s, list[i], "before its surface was destroyed");
        surface_zc_take_locked(s, &za, &zb);
        pthread_mutex_unlock(&s->lock);
        RKContext *c = cid ? context_by_id(d, cid) : NULL;
        if (c) pthread_mutex_lock(&c->out_lock);
        zc_drop2(za, zb);
        if (s->frame)      mpp_frame_deinit(&s->frame);
        if (s->zc_frame)   mpp_frame_deinit(&s->zc_frame);   /* routed between the take and out_lock */
        if (s->zc_prev)    mpp_frame_deinit(&s->zc_prev);
        pthread_mutex_lock(&s->lock);            /* a rotation or decoder teardown clears handles under this lock */
        fence_surface_free(d, s);
        pthread_mutex_unlock(&s->lock);
        if (s->prime_fd >= 0) close(s->prime_fd);
        if (s->priv_buf)   { mpp_buffer_put(s->priv_buf);        s->priv_buf   = NULL; }
        if (s->priv_group) { mpp_buffer_group_put(s->priv_group); s->priv_group = NULL; }
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        surface_slot_release(d, s);
        if (c) pthread_mutex_unlock(&c->out_lock);
    }
    return VA_STATUS_SUCCESS;
}

/* vaCreateSurfaces2 (new API with attributes) */
static VAStatus rk_CreateSurfaces2(VADriverContextP ctx,
                                    unsigned int format,
                                    unsigned int width, unsigned int height,
                                    VASurfaceID *ids, unsigned int n,
                                    VASurfaceAttrib *attribs,
                                    unsigned int n_attribs) {
    LOG("CreateSurfaces2: %ux%u fmt=0x%x n=%u n_attribs=%u",
        width, height, format, n, n_attribs);
    for (unsigned i = 0; i < n_attribs; i++) {
        LOG("  attrib[%u] type=%d flags=%d value=0x%x",
            i, attribs[i].type, attribs[i].flags,
            attribs[i].value.type == VAGenericValueTypeInteger
                ? (unsigned)attribs[i].value.value.i : 0u);
    }
    /* 10-bit if the RT format says so (VA_RT_FORMAT_YUV420_10 = 0x100) or the client
     * pinned the pixel format to P010; an explicit NV12 pixel format wins over the RT
     * format bit (ffmpeg creates 8-bit pools with RT 0x1, Chrome with 0x100 + no fourcc). */
    bool ten = (format & 0x100u) != 0;
    for (unsigned i = 0; i < n_attribs; i++) {
        if (attribs[i].type == VASurfaceAttribPixelFormat &&
            attribs[i].value.type == VAGenericValueTypeInteger) {
            unsigned fcc = (unsigned)attribs[i].value.value.i;
            if (fcc == VA_FOURCC_P010) ten = true;
            else if (fcc == VA_FOURCC_NV12) ten = false;
        }
    }
    /* Where the surface's memory comes from.  No memory type, or VA: the driver allocates, as always (a descriptor
       sent along with it is ignored, as before).  DRM_PRIME_2 / DRM_PRIME: the client's dma-buf becomes the surface
       ("imported surfaces" above).  Any other type cannot be honoured and is refused: a surface that silently is
       not the memory the client named shows the client stale pictures. */
    uint32_t mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    void    *ext      = NULL;
    for (unsigned i = 0; i < n_attribs; i++) {
        bool is_mem = attribs[i].type == VASurfaceAttribMemoryType, is_ext = attribs[i].type == VASurfaceAttribExternalBufferDescriptor;
        /* A memory type that is not an integer, or a descriptor that is not a pointer, cannot be read.  Skipping it
           would turn an import request back into a driver-allocated surface without a word. */
        if ((is_mem && attribs[i].value.type != VAGenericValueTypeInteger) ||
            (is_ext && attribs[i].value.type != VAGenericValueTypePointer)) {
            LOG("CreateSurfaces2: attribute %d has value type %d, refused", (int)attribs[i].type, (int)attribs[i].value.type);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (is_mem) mem_type = (uint32_t)attribs[i].value.value.i;
        else if (is_ext) ext = attribs[i].value.value.p;
    }
    /* A value that includes VA and comes with no buffer (a client passing the whole mask vaQuerySurfaceAttributes
       lists) names nothing to import: the driver allocates, as it did before the import existed. */
    if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_VA || ((mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_VA) && !ext))
        return create_surfaces_impl(ctx, (int)width, (int)height, ten, (int)n, ids, NULL);
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
        LOG("CreateSurfaces2: memory type 0x%x is not supported (VA, DRM_PRIME, DRM_PRIME_2)", mem_type);
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if (!ext || n < 1 || n > MAX_SURFACES) {
        LOG("CreateSurfaces2: import refused: %s, %u surfaces", ext ? "descriptor given" : "no external buffer descriptor", n);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    bool prime2 = mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    if (prime2 && n != 1) {                        /* one descriptor names one buffer */
        LOG("CreateSurfaces2: import refused: %u surfaces from one DRM_PRIME_2 descriptor", n);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    RkImport *im = calloc(n, sizeof *im);
    if (!im) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    VAStatus st = VA_STATUS_SUCCESS;
    for (unsigned i = 0; i < n && st == VA_STATUS_SUCCESS; i++) {
        int hs, vs;
        char why[RK_IMPORT_WHY] = "";
        st = prime2 ? rk_import_from_prime2((const VADRMPRIMESurfaceDescriptor *)ext, &im[i], why)
                    : rk_import_from_extbuf((const VASurfaceAttribExternalBuffers *)ext, i, &im[i], why);
        /* every buffer is checked before the first surface is made */
        if (st == VA_STATUS_SUCCESS) st = rk_import_layout(&im[i], width, height, &hs, &vs, why);
        if (st != VA_STATUS_SUCCESS) LOG("CreateSurfaces2: import refused (surface %u of %u): %s", i + 1, n, why);
        /* The call names a depth too: the RT format, or a pixel format attribute, which wins over it (`ten` above).
           The surface can only be what the buffer holds, so a call that asks for the other depth is refused rather
           than answered with a surface of a depth the client did not ask for. */
        else if (im[i].ten != ten) {
            LOG("CreateSurfaces2: import refused (surface %u of %u): the call asks for a %d-bit surface (RT format 0x%x), the buffer is %s",
                i + 1, n, ten ? 10 : 8, format, im[i].ten ? "P010" : "NV12");
            st = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
    }
    if (st == VA_STATUS_SUCCESS)
        st = create_surfaces_impl(ctx, (int)width, (int)height, im[0].ten, (int)n, ids, im);
    free(im);
    return st;
}

static VAStatus rk_CreateSurfaces(VADriverContextP ctx,
                                   int width, int height, int format,
                                   int n, VASurfaceID *ids) {
    return create_surfaces_impl(ctx, width, height, (format & 0x100) != 0, n, ids, NULL);
}

static VAStatus rk_CreateContext(VADriverContextP ctx,
                                  VAConfigID config_id,
                                  int width, int height,
                                  int flag,
                                  VASurfaceID *targets, int n_targets,
                                  VAContextID *out_id) {
    RKDriver *d = drv_from_ctx(ctx);
    (void)flag; (void)targets; (void)n_targets;

    RKConfig *cfg = config_by_id(d, config_id);
    if (!cfg) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (cfg->entrypoint == VAEntrypointVideoProc)      /* no decoder: a slot of its own kind, see "video processing" */
        return vpp_create(d, out_id);

    MppCodingType coding = profile_to_coding(cfg->profile);
    if (coding == MPP_VIDEO_CodingUnused)
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
#ifdef HAVE_RGA
    /* librga initialises itself implicitly inside the first API call a process
     * makes, and that cost has been reported as a 100 ms+ stall (librga#152).
     * Pay it here, when a decoder is being created, rather than on the decode
     * thread inside the first frame's copy. */
    rga_legacy_init();
#endif

    /* Build the decoder first, then claim a slot for it. The old order (claim a free slot, then spend
       milliseconds in mpp_create/mpp_init before marking it used) let two decoders starting at once
       (Firefox's media process, one shared VADisplay) take the same slot: same VAContextID for both, one
       MPP instance leaked, frames routed to the other decoder's surfaces. */
    LOG("CreateContext: config=0x%x %dx%d coding=%d",
        config_id, width, height, (int)coding);

    MppCtx  mpp = NULL;
    MppApi *mpi = NULL;
    MPP_RET ret = mpp_create(&mpp, &mpi);
    if (ret != MPP_OK) {
        LOG("mpp_create FAILED: %d", ret);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    LOG("CreateContext: mpp_create OK");

    ret = mpp_init(mpp, MPP_CTX_DEC, coding);
    if (ret != MPP_OK) {
        mpp_destroy(mpp);
        LOG("mpp_init FAILED: %d (coding=%d)", ret, (int)coding);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    LOG("CreateContext: mpp_init OK");

    /* Must be set after mpp_init: split_parse=0 means we send complete
     * access units; OUTPUT_BLOCK=0 makes decode_get_frame non-blocking. */
    MppDecCfg dec_cfg = NULL;
    mpp_dec_cfg_init(&dec_cfg);
    /* Start from the decoder's live configuration: MPP applies a SET_CFG field only when its value changed from
       what the config object holds, so turning a default-on option off needs the current values in the object. */
    mpi->control(mpp, MPP_DEC_GET_CFG, dec_cfg);
    mpp_dec_cfg_set_u32(dec_cfg, "base:split_parse", 0);
    /* MPP's default post-processing runs its IEP deinterlacer on field-coded H.264 (base:enable_vproc =
       MPP_VPROC_MODE_DEINTELACE, mpp.c): a field pair then comes out deinterlaced and sometimes as two frames
       (MPP_FRAME_FLAG_IEP_DEI_I4O2), which a VA-API client cannot map to its pictures.  Off: the decoded frame is
       the weaved pair, one output per picture pair, as the conformance references expect; deinterlacing is the
       player's job (ffmpeg/mpv filters). */
    mpp_dec_cfg_set_u32(dec_cfg, "base:enable_vproc", 0);
    mpi->control(mpp, MPP_DEC_SET_CFG, dec_cfg);
    mpp_dec_cfg_deinit(dec_cfg);

    int block = 0;
    mpi->control(mpp, MPP_SET_OUTPUT_BLOCK, (MppParam)&block);

    /* Emit every picture as soon as it is decoded, in decode order, instead
       of holding it back for output reordering.  A stateless VA-API client
       owns presentation order and blocks in vaSyncSurface on the exact
       surface it submitted; if MPP holds that picture waiting for later
       input, the client never submits the later input -- it is waiting on
       us -- and the sync deadline expires.  That deadlock is why B-frame
       streams fell back to software after a seek (the pre-roll submits too
       few pictures to satisfy a reorder window).  Telling MPP the truth
       here is better than telling the bitstream a lie about
       max_num_reorder_frames. */
    {
        RK_U32 immediate = 1;
        MPP_RET r = mpi->control(mpp, MPP_DEC_SET_IMMEDIATE_OUT, (MppParam)&immediate);
        LOG("CreateContext: MPP_DEC_SET_IMMEDIATE_OUT=1 -> %d%s",
            (int)r, r == MPP_OK ? "" : " (unsupported; reorder deadlock may persist)");
    }

    bool av1_defer = false;
    if (coding == MPP_VIDEO_CodingAV1 && av1_defer_ok()) {
        av1_defer = (mpp_av1d_rkva_enable(mpp) == MPP_OK);
        LOG("CreateContext: AV1 deferred refresh %s", av1_defer ? "enabled" : "refused by MPP (re-decode)");
    }

    for (unsigned i = 0; i < MAX_CONTEXTS; i++) {
        RKContext *c = &d->contexts[i];
        if (c->used) continue;                 /* busy: don't queue behind its frame copy or teardown */
        pthread_mutex_lock(&c->out_lock);      /* claim: test and mark in one step */
        if (c->used) { pthread_mutex_unlock(&c->out_lock); continue; }
        pthread_mutex_lock(&d->zc_lock);       /* zc_ctx_locked reads `used` and `life` of every slot */
        CTX_CLEAR(c);
        __atomic_store_n(&d->exports_decoded, false, __ATOMIC_RELEASE);   /* decided afresh for this decoder (see the AV1 size check) */
        c->mpp       = mpp;
        c->mpi       = mpi;
        c->config_id = config_id;
        c->profile   = cfg->profile;
        c->width     = width;
        c->height    = height;
        c->coding    = coding;
        c->sps_sent  = false;
        c->av1_defer = av1_defer;
        do c->life = __atomic_add_fetch(&g_ctx_life, 1, __ATOMIC_RELAXED); while (c->life == 0);
        c->pics_since_wait = PACE_AFTER;      /* paced until the client is seen to wait on a picture */
        c->start_left = pace_start_n();       /* and its first pictures are decoded before EndPicture returns */
        c->used      = true;
        pthread_mutex_unlock(&d->zc_lock);
        pthread_mutex_unlock(&c->out_lock);
        out_thread_start(c, d);
        /* decided once: the copy rules and the attach must agree for the decoder's whole life (out_started is
           cleared at teardown), and the cheap checks go first so other codecs never probe for vgem */
        c->fence_on = coding == MPP_VIDEO_CodingAV1 && c->out_started && fence_live();

        *out_id = CONTEXT_ID_BASE + i;
        return VA_STATUS_SUCCESS;
    }
    LOG("CreateContext: all %d context slots in use", MAX_CONTEXTS);
    mpp_destroy(mpp);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus rk_DestroyContext(VADriverContextP ctx, VAContextID id) {
    LOG("DestroyContext: ctx=0x%x", id);
    RKDriver *d = drv_from_ctx(ctx);
    if (vpp_by_id(d, id)) return vpp_destroy(d, id);
    RKContext *c = context_by_id(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    /* Teardown and clear under the slot's lock, so a vaSyncSurface on another thread (mpv's VO exporting a
       surface while its decoder thread abandons zero-copy) either finishes its drain first or finds the slot
       unused afterwards; it can never reach a half-destroyed decoder or a destroyed mutex. */
    /* av1_lock before out_lock, the order EndPicture and a forcing vaSyncSurface use (av1_submit takes out_lock
       repeatedly under av1_lock); the reverse order deadlocked a sync on a held AV1 picture against this teardown. */
    pthread_mutex_lock(&c->av1_lock);
    if (c->used) { av1_submit_stop(c); out_thread_stop(c); }   /* before out_lock: both threads take it */
    pthread_mutex_lock(&c->out_lock);
    if (!c->used) {                            /* lost a race with another DestroyContext */
        pthread_mutex_unlock(&c->out_lock); pthread_mutex_unlock(&c->av1_lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    LOG("DestroyContext: reset + drain + destroy");
    /* zero-copy frames of this decoder: copy each into its surface's own buffer (a later export or image of the
       surface stays right) and give MPP its buffers back before the decoder goes.  An export the client still holds
       keeps its dma-buf alive by itself. */
    for (int i = 0; i < MAX_SURFACES; i++) {
        RKSurface *zs = &d->surfaces[i];
        if (!zs->used || zs->ctx_id != id || (!zs->zc_frame && !zs->zc_prev)) continue;
        surface_zc_materialize(d, zs, false);
        MppFrame za, zb;
        pthread_mutex_lock(&zs->lock); surface_zc_take_locked(zs, &za, &zb); pthread_mutex_unlock(&zs->lock);
        zc_drop2(za, zb);
    }
    free(c->av1_pending.tiles_buf); c->av1_pending.tiles_buf = NULL; c->av1_pending.valid = false;
    rk_mpp_teardown_locked(c);
    fence_ctx_close(c, d);                     /* write fences: release what is pending, close this decoder's vgem fd */
    pthread_mutex_lock(&d->zc_lock);           /* no verdict is written into a slot while it is cleared */
    CTX_CLEAR(c);                              /* used = false, life = 0; out_lock and av1_lock untouched */
    pthread_mutex_unlock(&d->zc_lock);
    /* wake whoever waits in vaSyncSurface on this decoder's surfaces: they see life change and return at once */
    for (int i = 0; i < MAX_SURFACES; i++) {
        RKSurface *ws = &d->surfaces[i];
        if (!ws->used || ws->ctx_id != id) continue;
        pthread_mutex_lock(&ws->lock);
        /* Context ids are slot numbers and the next decoder gets this one again, so a surface that outlives its decoder
           (a frame the client still shows) lets go of the id here.  One whose picture is finished reads and exports as
           before; one whose picture this teardown dropped is marked, so that a sync on it reports the decode error.
           The id is compared again under the surface's lock: the test above ran without it, and another decoder may
           have taken the surface (BeginPicture) since. */
        if (ws->ctx_id == id) {
            if (!ws->decoded) ws->decode_failed = true;
            ws->ctx_id = 0;
        }
        pthread_cond_broadcast(&ws->cond); pthread_mutex_unlock(&ws->lock);
    }
    pthread_mutex_unlock(&c->out_lock); pthread_mutex_unlock(&c->av1_lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_CreateBuffer(VADriverContextP ctx,
                                 VAContextID context,
                                 VABufferType type,
                                 unsigned int size,
                                 unsigned int num_elements,
                                 void *data,
                                 VABufferID *out_id) {
    RKDriver *d = drv_from_ctx(ctx);
    (void)context;

    /* Claim the slot under the lock, allocate and fill outside it: an image buffer is a 25 MB malloc + memset
       at 4K 10-bit (ffmpeg's hwframe transfer creates one per frame), which would otherwise stall the decoding
       thread's per-slice vaCreateBuffer for milliseconds. The ID is not handed out until the buffer is ready. */
    RKBuffer *b = NULL;
    unsigned i;
    pthread_mutex_lock(&d->buf_lock);
    for (i = 0; i < MAX_BUFFERS; i++) {
        if (d->buffers[i].used) continue;
        b = &d->buffers[i];
        memset(b, 0, sizeof(*b));
        b->used = true;
        break;
    }
    pthread_mutex_unlock(&d->buf_lock);
    if (!b) return VA_STATUS_ERROR_ALLOCATION_FAILED;

    /* Room for one element even when the client states none: the readers check a buffer's size against their
       structure, not its element count. */
    size_t bytes = (size_t)size * (num_elements ? num_elements : 1);
    void *mem = malloc(bytes);
    if (!mem) {
        pthread_mutex_lock(&d->buf_lock);
        memset(b, 0, sizeof(*b));
        pthread_mutex_unlock(&d->buf_lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (data && num_elements) memcpy(mem, data, bytes);
    else                      memset(mem, 0, bytes);
    b->type         = type;
    b->size         = size;
    b->num_elements = num_elements;
    b->max_elements = num_elements;
    b->data         = mem;
    *out_id = BUFFER_ID_BASE + i;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_BufferSetNumElements(VADriverContextP ctx,
                                         VABufferID id, unsigned int n) {
    RKDriver *d = drv_from_ctx(ctx);
    RKBuffer *b = buffer_by_id(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (n > b->max_elements) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;   /* every reader trusts size * num_elements */
    b->num_elements = n;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_MapBuffer(VADriverContextP ctx,
                              VABufferID id, void **ptr) {
    RKDriver *d = drv_from_ctx(ctx);
    RKBuffer *b = buffer_by_id(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    *ptr = b->data;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_UnmapBuffer(VADriverContextP ctx, VABufferID id) {
    (void)ctx; (void)id;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_DestroyBuffer(VADriverContextP ctx, VABufferID id) {
    RKDriver *d = drv_from_ctx(ctx);
    pthread_mutex_lock(&d->buf_lock);
    RKBuffer *b = buffer_by_id(d, id);
    if (!b) { pthread_mutex_unlock(&d->buf_lock); return VA_STATUS_ERROR_INVALID_BUFFER; }
    if (!b->borrowed) free(b->data);   /* derived images alias MPP memory */
    memset(b, 0, sizeof(*b));
    pthread_mutex_unlock(&d->buf_lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_BeginPicture(VADriverContextP ctx,
                                 VAContextID ctx_id,
                                 VASurfaceID render_target) {
    LOG("BeginPicture: ctx=0x%x surface=0x%x", ctx_id, render_target);
    RKDriver  *d = drv_from_ctx(ctx);
    RKVpp     *v = vpp_by_id(d, ctx_id);
    if (v) return vpp_begin(d, v, ctx_id, render_target);   /* the target's decode state (gen, ctx_id, decoded) stays */
    RKContext *c = context_by_id(d, ctx_id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;

    c->render_target = render_target;
    c->n_pending     = 0;
    c->have_iq       = false;                /* the scaling lists are per picture: a client sends them with each one */
    c->have_iq_hevc  = false;

    /* H.264 second field of a pair: the same surface, straight after a first field (the two fields of a pair are
       consecutive in decoding order).  The surface keeps its generation and its "decoding" state: MPP outputs the
       pair as one frame, tagged with the first field's PTS. */
    c->h264_second_field = c->coding == MPP_VIDEO_CodingAVC && c->h264_expect_second_field &&
                           render_target == c->h264_field_sid;
    if (c->h264_second_field) {
        LOG("BeginPicture: surface=0x%x second field of the pair (generation kept)", render_target);
        return VA_STATUS_SUCCESS;
    }

    /* Reset surface state for this decode cycle.  priv_buf/prime_fd are kept
     * intact so ExportSurfaceHandle always returns a valid fd (the previous
     * decoded frame or the initial placeholder). assign_mpp_frame copies the
     * new decoded pixels into priv_buf without touching prime_fd. */
    RKSurface *s = surface_by_id(d, render_target);
    if (s) {
        MppFrame za, zb;
        pthread_mutex_lock(&s->lock);
        bool first = s->gen == 0, imported = s->pre_exported;
        s->decoded = false;
        s->decode_failed = false;
        s->ctx_id  = ctx_id;
        if (++s->gen == 0) s->gen = 1;
        fence_signal_locked(s, NULL);            /* the client reuses the buffer: whatever its old picture did, let the GPU go */
        s->vg_busy = false;
        pthread_cond_broadcast(&s->cond);        /* a pacing wait on the previous picture ends (gen changed) */
        if (first && imported && !c->importer) {
            c->importer = true;
            LOG("pace: context 0x%x: the client imports surfaces before decoding into them", ctx_id);
        }
        /* the client renders into it again: done with the old picture, taken or not (zero-copy evidence) */
        zc_verdict_locked(d, s, render_target, "before its surface was rendered into again");
        surface_zc_take_locked(s, &za, &zb);
        pthread_mutex_unlock(&s->lock);
        zc_drop2(za, zb);
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_RenderPicture(VADriverContextP ctx,
                                  VAContextID ctx_id,
                                  VABufferID *buffers, int n) {
    RKDriver  *d = drv_from_ctx(ctx);
    RKVpp     *v = vpp_by_id(d, ctx_id);
    if (v) return vpp_render(ctx, v, ctx_id, buffers, n);
    RKContext *c = context_by_id(d, ctx_id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;

    const int max_pending = (int)(sizeof c->pending / sizeof c->pending[0]);
    if (n > max_pending - c->n_pending) {
        LOG("RenderPicture: %d more buffers exceed the pending list (%d of %d taken): refused", n, c->n_pending, max_pending);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    for (int i = 0; i < n; i++) {
        c->pending[c->n_pending++] = buffers[i];
        /* Snapshot VAPictureParameterBufferH264 immediately */
        RKBuffer *b = buffer_by_id(d, buffers[i]);
        if (b && b->type == VAPictureParameterBufferType &&
            c->coding == MPP_VIDEO_CodingAVC &&
            b->size >= sizeof(VAPictureParameterBufferH264)) {
            memcpy(&c->last_pp, b->data,
                   sizeof(VAPictureParameterBufferH264));
        } else if (b && b->type == VAIQMatrixBufferType &&
                   c->coding == MPP_VIDEO_CodingAVC &&
                   b->size >= sizeof(VAIQMatrixBufferH264)) {
            memcpy(&c->last_iq, b->data, sizeof(VAIQMatrixBufferH264));
            c->have_iq = true;
        } else if (b && b->type == VAPictureParameterBufferType &&
                   c->coding == MPP_VIDEO_CodingHEVC &&
                   b->size >= sizeof(VAPictureParameterBufferHEVC)) {
            memcpy(&c->last_pp_hevc, b->data,
                   sizeof(VAPictureParameterBufferHEVC));
        } else if (b && b->type == VAIQMatrixBufferType &&
                   c->coding == MPP_VIDEO_CodingHEVC &&
                   b->size >= sizeof(VAIQMatrixBufferHEVC)) {
            memcpy(&c->last_iq_hevc, b->data, sizeof(VAIQMatrixBufferHEVC));
            c->have_iq_hevc = true;
        
        } else if (b && b->type == VAPictureParameterBufferType &&
                   c->coding == MPP_VIDEO_CodingAV1 &&
                   b->size >= sizeof(VADecPictureParameterBufferAV1)) {
            memcpy(&c->last_pp_av1, b->data, sizeof(VADecPictureParameterBufferAV1));
            c->have_pp_av1 = true;
        }
    }
    return VA_STATUS_SUCCESS;
}

/* Route one MPP output frame to the right surface and mark it decoded.
 * Shared by EndPicture poll loops and the SyncSurface drain loop. */
/* NV15 -> P010 row repack ("Deep Ink").
 * MPP emits 10-bit YUV as NV15: fully packed, 5 bytes per 4 samples, no padding
 * bits.  Every consumer of this surface (the export descriptor above, Firefox,
 * Chrome, mpv) was promised P010: one uint16 per sample, 10 significant bits,
 * MSB-aligned.  Until now the copy below moved the packed bytes verbatim under
 * the P010 label -- solid green (HEVC) / corruption (VP9 Profile 2).
 * Unpack math per the canonical CPU reference (nyanmisaka ffmpeg-rockchip,
 * nv15_20ToYUV_c): sample x lives at bit offset x*10 of the row; read two
 * little-endian bytes, shift, mask to 10 bits; P010 wants it << 6. */
/* NV15 is periodic: every 5 bytes hold exactly 4 samples at bit offsets
 * 0/10/20/30.  At 4096x1714 this runs ~10.5M times per frame, 24 times a
 * second, on the decode thread, so it is worth vectorising.
 *
 * NEON path (8 samples / 10 bytes per iteration): one byte-table shuffle
 * gathers the little-endian 16-bit word containing each sample, one variable
 * right shift aligns all eight lanes, mask to 10 bits, shift left 6 for P010.
 * The x + 16 <= n guard keeps the 16-byte load inside the row's own packed
 * bytes: at the last iteration the read ends 4 bytes before the row does.
 * The scalar paths (4-at-a-time, then per sample) cover the tail and non-NEON
 * builds.  All three compute identical bits -- same math as nyanmisaka's
 * nv15_20ToYUV_c -- so output is bit-exact whichever runs. */
static inline void nv15_row_to_p010(const uint8_t *srow, uint16_t *drow, int n)
{
    int x = 0;
#if defined(__aarch64__)
    {
        static const uint8_t gather[16] = { 0,1, 1,2, 2,3, 3,4, 5,6, 6,7, 7,8, 8,9 };
        const uint8x16_t tbl = vld1q_u8(gather);
        const int16x8_t  rsh = { 0, -2, -4, -6, 0, -2, -4, -6 };
        const uint16x8_t msk = vdupq_n_u16(0x03FF);
        for (; x + 16 <= n; x += 8, srow += 10, drow += 8) {
            uint16x8_t v = vreinterpretq_u16_u8(vqtbl1q_u8(vld1q_u8(srow), tbl));
            v = vandq_u16(vshlq_u16(v, rsh), msk);
            vst1q_u16(drow, vshlq_n_u16(v, 6));
        }
    }
#endif
    for (; x + 4 <= n; x += 4, srow += 5, drow += 4) {
        uint32_t lo = (uint32_t)srow[0]        | ((uint32_t)srow[1] << 8) |
                     ((uint32_t)srow[2] << 16) | ((uint32_t)srow[3] << 24);
        uint32_t hi = (uint32_t)srow[4];
        drow[0] = (uint16_t)(( lo         & 0x3FFu) << 6);
        drow[1] = (uint16_t)(((lo >> 10)  & 0x3FFu) << 6);
        drow[2] = (uint16_t)(((lo >> 20)  & 0x3FFu) << 6);
        drow[3] = (uint16_t)((((lo >> 30) | (hi << 2)) & 0x3FFu) << 6);
    }
    for (int i = 0; x < n; x++, i++) {          /* fewer than 4 samples left */
        int pos = (i * 10) >> 3, sh = (i * 10) & 7;
        drow[i] = (uint16_t)(((((uint16_t)srow[pos] |
                                ((uint16_t)srow[pos + 1] << 8)) >> sh) & 0x3FF) << 6);
    }
}

#ifdef HAVE_RGA
/* RGA3 writes true P010 only when librga and the kernel's RGA3 driver both pass the 10-bit mode on
 * (airockchip/librga#45).  With an older pair the blit still succeeds but writes packed NV15, which the
 * client reads as a green and purple picture squeezed to the left (rockchip-vaapi#4).  So the RGA is
 * checked against the CPU repack (the first and last row of each plane) on a picture in one of the
 * driver's own buffers.  0 = not decided yet: only such pictures take the RGA, and one the check cannot
 * judge is repacked on the CPU; 1 = the RGA writes P010; -1 = it does not: every 10-bit picture takes the
 * CPU repack.  A -1 always wins over a 1 decided at the same moment. */
static int rga_p010_state;

/* 1 = the rows match, 0 = they differ, -1 = cannot tell: no memory, or every sample compared is 0, where a
   packed and a repacked row are the same bytes (decide on a later picture) */
static int rga_p010_rows_match(const uint8_t *src, int src_bs, int src_vs, const uint8_t *dst, int dst_hs, int dst_vs,
                               int w, int h)
{
    uint16_t *ref = malloc((size_t)w * sizeof *ref);
    if (!ref) return -1;
    const uint8_t *su = src + (size_t)src_bs * src_vs, *du = dst + (size_t)dst_hs * 2 * dst_vs;
    const struct { const uint8_t *s, *d; int row; } rows[] = {
        { src, dst, 0 }, { src, dst, h - 1 }, { su, du, 0 }, { su, du, h / 2 - 1 },
    };
    int match = 1, nonzero = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0] && match; i++) {
        nv15_row_to_p010(rows[i].s + (size_t)rows[i].row * src_bs, ref, w);
        for (int x = 0; x < w && !nonzero; x++) nonzero = ref[x] != 0;
        match = memcmp(ref, rows[i].d + (size_t)rows[i].row * dst_hs * 2, (size_t)w * 2) == 0;
    }
    free(ref);
    if (match && !nonzero) return -1;
    return match;
}
#endif

/* Copy (or repack) one decoded MPP frame into the surface's own buffer, priv_buf, at the layout ExportSurfaceHandle
 * reported.  Returns the assign_mpp_frame `copied=` code (0 = nothing copied, -1 = the picture cannot go into this
 * surface and was not written); out_w and out_h get the picture size actually written.  Does not consume the frame. */
/* dbuf/dhs/dvs: the destination buffer and layout, read by the caller under s->lock (surface_grow may swap them; the
   caller holds a reference on dbuf for the duration of the copy). */
static int rk_copy_into_surface(MppFrame frame, RKSurface *s, VASurfaceID sid, MppBuffer dbuf, int dhs, int dvs, bool no_infence,
                                int *out_w, int *out_h)
{
    (void)no_infence;                            /* used by the RGA lanes only */
    MppBuffer      buf    = mpp_frame_get_buffer(frame);
    int            fwidth = (int)mpp_frame_get_width(frame);
    int            fheight= (int)mpp_frame_get_height(frame);
    int            fhs    = (int)mpp_frame_get_hor_stride(frame);
    int            fvs    = (int)mpp_frame_get_ver_stride(frame);
    MppFrameFormat ffmt   = mpp_frame_get_fmt(frame);

    int  copy_w = fwidth  > 0 ? fwidth  : s->width;
    int  copy_h = fheight > 0 ? fheight : s->height;
    int  src_hs = fhs > 0 ? fhs : copy_w;
    int  src_vs = fvs > 0 ? fvs : copy_h;
    bool i10    = MPP_FRAME_FMT_IS_YUV_10BIT(ffmt);
    int  bpp    = i10 ? 2 : 1;
    /* Monochrome H.264 (4:0:0): MPP returns a luma-only frame (MPP_FMT_YUV400), the surface is NV12: copy the
       luma and fill the chroma plane with grey.  Reading a chroma plane the frame does not have ran past the
       buffer (ffmpeg crashed on the JVT HPCAMOLQ/HPCVMOLQ vectors). */
    bool mono   = (ffmt & MPP_FRAME_FMT_MASK) == MPP_FMT_YUV400;
    int  copied = 0;
    /* A client's own buffer (imported surface) has the size and layout of ONE bit depth, the one its fourcc named at
       vaCreateSurfaces.  A picture of the other depth does not fit that layout -- a 10-bit picture is twice the bytes
       and would run past an 8-bit buffer -- so it is not written at all.  (The driver's own surfaces are sized for
       either depth and take the picture, with the warning in assign_mpp_frame.)  The stream's depth is not known
       when the surface is created; AV1 refuses such a picture before it is decoded (do_av1_decode_locked). */
    if (s->imported && dbuf == s->priv_buf && i10 != s->rt_10bit) {
        LOG("assign_mpp_frame: WARNING imported surface=0x%x is %s, MPP decoded a %d-bit picture — not written",
            (unsigned)sid, s->rt_10bit ? "P010" : "NV12", i10 ? 10 : 8);
        *out_w = 0; *out_h = 0;                  /* nothing was written: the surface keeps the size it had */
        return -1;                               /* the caller marks the surface: vaSyncSurface must not say success */
    }
    void *src = buf ? mpp_buffer_get_ptr(buf) : NULL;
    void *dst = dbuf ? mpp_buffer_get_ptr(dbuf) : NULL;
    /* The destination layout must match what ExportSurfaceHandle already
       reported, not MPP's frame stride.  Clients import the dma-buf once --
       Chromium does so at frame-pool creation, before any decode -- and never
       re-read the layout, so writing at MPP's stride puts the chroma plane at
       the wrong offset.  MPP does not use the alignment the surface was
       created with; observed on RK3588:
           3840x2160 -> MPP frame stride 3840x2176
           1920x1080 -> MPP frame stride 2304x1088
       Re-stride here instead: read with src_hs, write with dst_hs. */
    int dst_hs = dhs ? dhs : copy_w;
    int dst_vs = dvs ? dvs : copy_h;
    /* A picture larger than the surface was created for (AV1 sequence change inside one VA context, libaom
       av1-1-b8-03-sizeup) must never be copied past the placeholder: clamp, and tell the log.  The client sees
       a cropped picture rather than a corrupted heap. */
    if (copy_w > dst_hs || copy_h > dst_vs) {
        LOG("assign_mpp_frame: WARNING surface=0x%x holds %dx%d but MPP decoded %dx%d — cropping",
            (unsigned)sid, dst_hs, dst_vs, copy_w, copy_h);
        if (copy_w > dst_hs) copy_w = dst_hs;
        if (copy_h > dst_vs) copy_h = dst_vs;
    }
    /* A client's own buffer (imported surface) may end before vstride / 2 chroma rows: never write past what it has. */
    if (s->imported && dbuf == s->priv_buf && copy_h > s->imp_rows) {
        LOG("assign_mpp_frame: WARNING imported surface=0x%x has room for %d rows, MPP decoded %d — cropping",
            (unsigned)sid, s->imp_rows, copy_h);
        copy_h = s->imp_rows;
    }
    /* 4:2:0 chroma of an odd-sized picture (VP8, VP9, AV1): ceil(h / 2) rows of ceil(w / 2) Cb/Cr pairs, one more
       sample or row than the luma size says.  Where the frame's strides or the destination have no room for them
       (a client's buffer whose pitch is the odd width) the copy stays at the luma size. */
    int uv_w = copy_w + (copy_w & 1), uv_h = (copy_h + 1) / 2;
    int dst_uv_rows = (s->imported && dbuf == s->priv_buf)
                    ? (int)((s->imp_size - (size_t)dst_hs * bpp * dst_vs) / ((size_t)dst_hs * bpp)) : dst_vs / 2;
    if (uv_w > dst_hs || uv_w > (i10 ? src_hs * 8 / 10 : src_hs)) uv_w = copy_w;
    if (uv_h > src_vs / 2 || uv_h > dst_uv_rows) uv_h = copy_h / 2;
    /* The CPU lanes read copy_h rows and uv_h chroma rows at the frame's strides: never past the decoder's buffer,
       whatever the frame states. */
    if (src && copy_w > 0 && copy_h > 0) {
        size_t row = i10 ? ((size_t)copy_w * 10 + 7) / 8 : (size_t)copy_w;
        size_t uv_row = i10 ? ((size_t)uv_w * 10 + 7) / 8 : (size_t)uv_w;
        size_t end = (size_t)(copy_h - 1) * src_hs + row;
        size_t uv_end = !mono && uv_h ? (size_t)src_hs * src_vs + (size_t)(uv_h - 1) * src_hs + uv_row : 0;
        if (uv_end > end) end = uv_end;
        if (end > mpp_buffer_get_size(buf)) {
            LOG("assign_mpp_frame: WARNING surface=0x%x: a %dx%d picture at stride %dx%d does not fit MPP's buffer of %zu bytes -- not written",
                (unsigned)sid, copy_w, copy_h, src_hs, src_vs, mpp_buffer_get_size(buf));
            *out_w = 0; *out_h = 0;
            return -1;
        }
    }
    /* chroma rows the RKVA_DUMP debug valve below may read back from the destination: all of the layout's for the
       driver's own buffer, only those the buffer has for a client's */
    int dump_uv_rows = (s->imported && dbuf == s->priv_buf && s->imp_rows < dst_vs) ? s->imp_rows / 2 : dst_vs / 2;
#ifdef HAVE_RGA
    /* Offload the plane copy to RGA, the RK3588 2D blitter, which handles
       strided NV12->NV12 in hardware, dma-buf to dma-buf.  At 4K the CPU
       memcpy moves 12.4MB per frame (~6ms, about a third of the 16.7ms budget
       at 60fps) on the decode path, which shows up as dropped frames.
       memcpy stays the fallback. */
    /* RKVA_RGA_COPY: "0" turns every RGA copy off (8-bit imcopy and the
       10-bit NV15->P010 lane); "1" also enables the 8-bit imcopy.  Default:
       8-bit copies stay on the CPU (as in 2.1.5), 10-bit uses the RGA lane.
       Rationale: the RGA does not take part in the GPU's implicit fencing on
       these kernels, so a fast RGA rewrite of a buffer the compositor may
       still be reading can tear; the 6 ms memcpy rarely collided, the 1 ms
       blit can.  Reported as intermittent artifacts in Chrome after long
       8-bit VP9 sessions with 2.2.0-rc1.  8-bit stays opt-in: the in-fence
       passed below holds nothing back (rga_read_fence), and the decode copy's
       own wait for the readers (assign_mpp_frame) is not measured with it and
       does not cover pre-exported surfaces (Chromium). */
    const char *rga_sw = getenv("RKVA_RGA_COPY");
    bool rga_off    = (rga_sw && rga_sw[0] == '0');
    bool rga_8bit   = (rga_sw && rga_sw[0] == '1');
    if (rga_8bit && !rga_off && !i10 && !mono && buf && dbuf && !((copy_w | copy_h) & 1) && rga_legacy_init()) {
        int sfd = mpp_buffer_get_fd(buf);
        int dfd = mpp_buffer_get_fd(dbuf);
        size_t need_src = (size_t)src_hs * src_vs * 3 / 2;
        size_t need_dst = (size_t)dst_hs * dst_vs * 3 / 2;
        /* Only describe what the buffers really hold: an over-described rect
           makes the RGA fail to map the buffer ("src channel map job buffer
           failed") and we would rather take the CPU path than that. */
        if (sfd > 0 && dfd > 0 && mpp_buffer_get_size(buf) >= need_src &&
            mpp_buffer_get_size(dbuf) >= need_dst &&
            rga3_stride_ok(src_hs, src_vs, false) && rga3_stride_ok(dst_hs, dst_vs, false)) {
            rga_info_t rs = {0}, rd = {0};
            rs.fd = sfd; rs.mmuFlag = 1;
            rga_set_rect(&rs.rect, 0, 0, copy_w, copy_h, src_hs, src_vs, RK_FORMAT_YCbCr_420_SP);
            rd.fd = dfd; rd.mmuFlag = 1; rd.core = RGA3_CORES;
            rga_set_rect(&rd.rect, 0, 0, copy_w, copy_h, dst_hs, dst_vs, RK_FORMAT_YCbCr_420_SP);
            int fence = rga_read_fence(dfd, no_infence);
            rd.in_fence_fd = fence;
            if (c_RkRgaBlit(&rs, &rd, NULL) == 0)
                copied = 2;   /* 2 = RGA hardware blit */
            rga_fence_done(fence);
        }
    }
#endif
#ifdef HAVE_RGA
    /* 10-bit: NV15 -> P010 on RGA3 instead of the CPU repack below.  RGA3
       writes true P010 when the destination is described as the SAME format
       as the packed source (RK_FORMAT_YCbCr_420_SP_10B) with the legacy
       rga_info_t 10-bit flags set (is_10b_compact = is_10b_endian = 1) --
       librga's RK_FORMAT_P010 is rejected by the hardware, which is how this
       was once misread as "closed by silicon".  Strides are BYTE pitches on
       both sides (packed 10-bit plane, and 2 bytes per P010 sample).  Verified
       bit-exact against nv15_row_to_p010() on RK3588 (3840x2160 and 1920x1080:
       0 mismatches; 3.8 ms/frame at 4K vs the CPU on the decode thread).
       Only with a librga and kernel that pass the 10-bit mode on: checked on
       a picture in one of the driver's own buffers (rga_p010_state).  Only a
       width that is a multiple of 4 and an even height: the kernel's RGA3
       driver calls anything else a 10-bit alignment error and logs it for
       every picture.  RKVA_RGA_P010=0 forces the CPU repack. */
    int rga10 = __atomic_load_n(&rga_p010_state, __ATOMIC_RELAXED);
    if (!copied && !rga_off && i10 && buf && dbuf && (copy_w & 3) == 0 && (copy_h & 1) == 0 &&
        (rga10 > 0 || (rga10 == 0 && src && dst && !s->imported))) {
        const char *sw = getenv("RKVA_RGA_P010");
        if (!(sw && sw[0] == '0')) {
            int sfd = mpp_buffer_get_fd(buf);
            int dfd = mpp_buffer_get_fd(dbuf);
            size_t need_src = (size_t)src_hs * src_vs * 3 / 2;
            size_t need_dst = (size_t)dst_hs * 2 * dst_vs * 3 / 2;
            if (rga_legacy_init() && sfd > 0 && dfd > 0 &&
                mpp_buffer_get_size(buf) >= need_src && mpp_buffer_get_size(dbuf) >= need_dst &&
                rga3_stride_ok(src_hs, src_vs, true) && rga3_stride_ok(dst_hs * 2, dst_vs, true)) {
                rga_info_t rs = {0}, rd = {0};
                rs.fd = sfd; rs.mmuFlag = 1;
                rga_set_rect(&rs.rect, 0, 0, copy_w, copy_h, src_hs, src_vs,
                             RK_FORMAT_YCbCr_420_SP_10B);
                rd.fd = dfd; rd.mmuFlag = 1; rd.core = RGA3_CORES;
                rd.is_10b_compact = 1; rd.is_10b_endian = 1;
                rga_set_rect(&rd.rect, 0, 0, copy_w, copy_h, dst_hs * 2, dst_vs,
                             RK_FORMAT_YCbCr_420_SP_10B);
                int fence = rga_read_fence(dfd, no_infence);
                rd.in_fence_fd = fence;
                int ret = c_RkRgaBlit(&rs, &rd, NULL);
                rga_fence_done(fence);
                if (ret == 0 && rga10 == 0) {
                    /* our own buffer (the gate above): uncached MPP DRM memory, read as it is (no sync ioctl,
                       which would wait on a fence of ours) */
                    int m = rga_p010_rows_match(src, src_hs, src_vs, dst, dst_hs, dst_vs, copy_w, copy_h), zero = 0;
                    if (m == 0) {
                        __atomic_store_n(&rga_p010_state, -1, __ATOMIC_RELAXED);
                        LOG("rga: the RGA wrote packed 10-bit, not P010 (librga or kernel without the 10-bit mode, "
                            "airockchip/librga#45): 10-bit pictures take the CPU repack");
                    } else if (m == 1 && __atomic_compare_exchange_n(&rga_p010_state, &zero, 1, false,
                                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                        LOG("rga: NV15->P010 checked against the CPU repack: the RGA writes P010");
                    }
                }
                rga10 = __atomic_load_n(&rga_p010_state, __ATOMIC_RELAXED);   /* a -1 stored during the blit wins */
                if (ret == 0 && rga10 <= 0) {
                    /* not trusted (the check failed or could not tell): the CPU repack below rewrites this picture */
                } else if (ret == 0) {
                    copied = 4;   /* 4 = RGA NV15->P010 hardware blit */
                    /* Same debug valve as the CPU repack: dump ONE P010 frame
                       (RKVA_DUMP=<file>) so the two lanes can be cmp'd. */
                    static int dumped_rga = 0;
                    const char *dump = getenv("RKVA_DUMP");
                    if (dump && !dumped_rga && dst) {
                        FILE *df = fopen(dump, "wb");
                        if (df) {
                            const uint8_t *dp = (const uint8_t *)dst;
                            fwrite(dp, 1, (size_t)dst_hs * 2 * dst_vs, df);
                            fwrite(dp + (size_t)dst_hs * 2 * dst_vs, 1, (size_t)dst_hs * 2 * dump_uv_rows, df);
                            fclose(df);
                            dumped_rga = 1;
                            LOG("rga: dumped P010 frame %dx%d stride=%d to %s", copy_w, copy_h, dst_hs, dump);
                        }
                    }
                } else {
                    static int warned = 0;
                    if (!warned) { LOG("RGA NV15->P010 blit failed ret=%d, falling back to CPU repack", ret); warned = 1; }
                }
            }
        }
    }
#endif
    if (!copied && src && dst && i10) {
        /* repack NV15 -> P010 (nv15_row_to_p010).  MPP's hor_stride is the byte stride of the packed plane, the
           one the decoder hardware was programmed with. */
        const uint8_t *sy = (const uint8_t *)src;
        uint8_t       *dy = (uint8_t       *)dst;
        for (int r = 0; r < copy_h; r++)
            nv15_row_to_p010(sy + (size_t)r * src_hs,
                             (uint16_t *)(dy + (size_t)r * dst_hs * 2), copy_w);
        const uint8_t *su = sy + (size_t)src_hs * src_vs;
        uint8_t       *du = dy + (size_t)dst_hs * 2 * dst_vs;
        for (int r = 0; r < uv_h; r++)
            nv15_row_to_p010(su + (size_t)r * src_hs,
                             (uint16_t *)(du + (size_t)r * dst_hs * 2), uv_w);
        copied = 3;   /* 3 = NV15->P010 CPU repack */
        /* Deep Ink debug valve: dump ONE repacked frame as raw P010 for
         * GL-free verification (ffmpeg -f rawvideo -pix_fmt p010le). */
        static int dumped = 0;
        const char *dump = getenv("RKVA_DUMP");
        if (dump && !dumped) {
            FILE *df = fopen(dump, "wb");
            if (df) {
                fwrite(dy, 1, (size_t)dst_hs * 2 * dst_vs, df);          /* Y  */
                fwrite(du, 1, (size_t)dst_hs * 2 * dump_uv_rows, df);    /* UV */
                fclose(df);
                dumped = 1;
                LOG("deepink: dumped P010 frame %dx%d stride=%d to %s",
                    copy_w, copy_h, dst_hs, dump);
            }
        }
    }
    if (!copied && src && dst) {
        const uint8_t *sy = (const uint8_t *)src;
        uint8_t       *dy = (uint8_t       *)dst;
        int row_bytes = (copy_w < dst_hs ? copy_w : dst_hs) * bpp;
        if (row_bytes > src_hs * bpp) row_bytes = src_hs * bpp;
        for (int r = 0; r < copy_h; r++)
            memcpy(dy + (size_t)r * dst_hs * bpp,
                   sy + (size_t)r * src_hs * bpp,
                   (size_t)row_bytes);
        const uint8_t *su = sy + (size_t)src_hs * src_vs * bpp;
        uint8_t       *du = dy + (size_t)dst_hs * dst_vs * bpp;
        size_t uv_bytes = (size_t)row_bytes + (uv_w > copy_w ? bpp : 0);
        for (int r = 0; r < uv_h; r++) {
            if (mono)
                memset(du + (size_t)r * dst_hs * bpp, 0x80, uv_bytes);
            else
                memcpy(du + (size_t)r * dst_hs * bpp,
                       su + (size_t)r * src_hs * bpp,
                       uv_bytes);
        }
        copied = 1;
    }
    *out_w = copy_w; *out_h = copy_h;
    return copied;
}

static bool zc_enabled(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RKVA_ZERO_COPY"); v = (e && e[0] == '0') ? 0 : 1; }
    return v == 1;
}

/* Copy a held zero-copy frame into priv_buf for a reader of the surface's own buffer; release the frame unless the
 * client was handed MPP's buffer (keep_exported).  Caller must not hold s->lock. */
static void surface_zc_materialize(RKDriver *d, RKSurface *s, bool keep_exported) {
    MppFrame drop = NULL;
    pthread_mutex_lock(&s->lock);
    if (s->zc_frame) {
        int w = 0, h = 0;
        long long t0 = rk_now_us();
        int copied = rk_copy_into_surface(s->zc_frame, s, (VASurfaceID)(SURFACE_ID_BASE + (unsigned)(s - d->surfaces)),
                                          s->priv_buf, s->hstride, s->vstride, false, &w, &h);   /* under s->lock; never an imported surface */
        if (w > 0) s->width = w;
        if (h > 0) s->height = h;
        LOG("zero-copy: surface=0x%x read without an export: copied=%d copy_us=%lld%s",
            (unsigned)(SURFACE_ID_BASE + (unsigned)(s - d->surfaces)), copied, rk_now_us() - t0,
            (keep_exported && s->zc_exported) ? " (frame kept: exported)" : "");
        if (!(keep_exported && s->zc_exported)) { drop = s->zc_frame; s->zc_frame = NULL; s->zc_exported = false; }
    }
    pthread_mutex_unlock(&s->lock);
    if (drop) mpp_frame_deinit(&drop);
}

/* The client renders into the surface again / destroys it: drop the frames it held.  Caller holds s->lock;
 * the frames are returned for deinit after the unlock. */
static void surface_zc_take_locked(RKSurface *s, MppFrame *a, MppFrame *b) {
    *a = s->zc_frame; *b = s->zc_prev;
    s->zc_frame = NULL; s->zc_prev = NULL; s->zc_exported = false;
}
static void zc_drop2(MppFrame a, MppFrame b) { if (a) mpp_frame_deinit(&a); if (b) mpp_frame_deinit(&b); }

/* Caller must hold c->out_lock: this pops c->decode_queue. */
static void assign_mpp_frame(MppFrame frame, RKContext *c, RKDriver *d)
{
    if (mpp_frame_get_info_change(frame)) {
        LOG("assign_mpp_frame: info_change → acknowledged, render_target=0x%x",
            (unsigned)c->render_target);
        c->mpi->control(c->mpp, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
        mpp_frame_deinit(&frame);
        return;
    }

    RK_S64      raw_pts = mpp_frame_get_pts(frame);
    VASurfaceID sid     = (VASurfaceID)raw_pts;
    RKSurface  *s       = sid ? surface_by_id(d, sid) : NULL;

    if (!s && ((uint64_t)raw_pts >> 32)) {
        /* a tagged picture (every codec tags since 3.5.0) whose surface is gone (destroyed in flight): the FIFO below
           would write it into whatever surface heads the queue (and, for AV1, wait there on that surface's fence) */
        if (c->dq_head != c->dq_tail && c->decode_queue[c->dq_head] == sid)
            c->dq_head = (c->dq_head + 1) & 63;
        LOG("assign_mpp_frame: PTS=0x%llx: its surface is gone, dropped", (unsigned long long)raw_pts);
        mpp_frame_deinit(&frame);
        return;
    }
    if (!s) {
        if (c->dq_head != c->dq_tail) {
            sid = c->decode_queue[c->dq_head];
            c->dq_head = (c->dq_head + 1) & 63;
            LOG("assign_mpp_frame: PTS=0x%llx unmapped, FIFO → surface=0x%x",
                (unsigned long long)raw_pts, (unsigned)sid);
        }
        s = sid ? surface_by_id(d, sid) : NULL;
    } else {
        /* PTS valid — advance FIFO head only if this surface is at the front */
        if (c->dq_head != c->dq_tail && c->decode_queue[c->dq_head] == sid)
            c->dq_head = (c->dq_head + 1) & 63;
    }

    if (!s) {
        LOG("assign_mpp_frame: PTS=0x%llx surface not found, dropped",
            (unsigned long long)raw_pts);
        mpp_frame_deinit(&frame);
        return;
    }
    /* Packets carry the surface generation in the PTS high word (rk_surface_pts, every codec; 0 = untagged).  Checked here
       without the lock to drop early, and again under s->lock before the frame is installed: BeginPicture can
       re-target the surface (gen++) during the copy below, and the old picture must not complete the new one. */
    uint32_t pgen   = (uint32_t)((uint64_t)raw_pts >> 32);
    bool     tagged = pgen && (VASurfaceID)raw_pts == sid;
    if (tagged && pgen != __atomic_load_n(&s->gen, __ATOMIC_RELAXED)) {
        LOG("assign_mpp_frame: surface=0x%x output for an earlier picture (gen %u, surface now %u) dropped",
            (unsigned)sid, pgen, s->gen);
        mpp_frame_deinit(&frame);
        return;
    }

    MppBuffer      buf    = mpp_frame_get_buffer(frame);
    int            fwidth = (int)mpp_frame_get_width(frame);
    int            fheight= (int)mpp_frame_get_height(frame);
    int            fhs    = (int)mpp_frame_get_hor_stride(frame);
    int            fvs    = (int)mpp_frame_get_ver_stride(frame);
    MppFrameFormat ffmt   = mpp_frame_get_fmt(frame);
    unsigned       fmode  = mpp_frame_get_mode(frame);   /* field flags for the log; the frame may be released before it */

    /* 8-bit zero-copy: keep MPP's frame (see RKSurface.zc_frame) */
    int zfd = buf ? mpp_buffer_get_fd(buf) : -1;
    /* a frame zero-copy can keep, whatever the surface.  Invariant 2: an exported pitch is 64-aligned (a 16-aligned
       one green-screens the RK3588 EGL importer, REPRO.md).  MPP aligns AV1/H.264/VP8 frames up to 1920 wide to 16
       only (854 -> 864, 426 -> 432), so those take the copy into the 64-aligned surface buffer.  With fhs % 64 == 0
       the chroma plane's offset (fhs * fvs) and pitch are 64-aligned too. */
    bool zfit = !MPP_FRAME_FMT_IS_YUV_10BIT(ffmt) && (ffmt & MPP_FRAME_FMT_MASK) == MPP_FMT_YUV420SP &&
                zfd > 0 && fwidth > 0 && fheight > 0 && fhs >= fwidth && fvs >= fheight && (fhs % 64) == 0 &&
                mpp_buffer_get_size(buf) >= (size_t)fhs * fvs * 3 / 2;
    __atomic_store_n(&c->zc_fit, zfit, __ATOMIC_RELEASE);   /* zc_count_locked: no "zero-copy on" for a decoder that never can */
    if (zc_enabled() && __atomic_load_n(&c->zc_ok, __ATOMIC_ACQUIRE) && zfit &&
        !s->imported &&                          /* the client samples its own buffer: the picture must be copied into it */
        fwidth <= (s->hstride ? s->hstride : s->width) && fheight <= (s->vstride ? s->vstride : s->height)) {
        MppFrame drop = NULL;
        pthread_mutex_lock(&s->lock);
        if (tagged && pgen != s->gen) {          /* re-targeted while the frame was in flight */
            pthread_mutex_unlock(&s->lock);
            LOG("assign_mpp_frame: surface=0x%x re-targeted meanwhile (gen %u, now %u): zero-copy frame dropped",
                (unsigned)sid, pgen, s->gen);
            mpp_frame_deinit(&frame);
            return;
        }
        if (s->zc_frame) {                       /* a second output for this picture (should not happen) */
            if (s->zc_exported) { drop = s->zc_prev; s->zc_prev = s->zc_frame; }   /* the client may be showing it */
            else drop = s->zc_frame;
            LOG("assign_mpp_frame: surface=0x%x already held a frame (exported=%d)", (unsigned)sid, s->zc_exported);
        }
        s->zc_frame = frame; s->zc_fd = zfd; s->zc_hs = fhs; s->zc_vs = fvs; s->zc_size = mpp_buffer_get_size(buf);
        s->zc_exported = false;
        s->frame  = NULL;
        s->fmt    = ffmt;
        s->width  = fwidth;
        s->height = fheight;
        s->decoded = true;
        if (s->vg_fence && s->vg_gen == pgen) fence_signal_locked(s, NULL);   /* nothing more lands in this surface's buffer */
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        if (drop) mpp_frame_deinit(&drop);
        LOG("assign_mpp_frame: surface=0x%x MPP %dx%d stride=%dx%d fmt=0x%x zero-copy fd=%d",
            (unsigned)sid, fwidth, fheight, fhs, fvs, (unsigned)ffmt, zfd);
        return;
    }

    int copy_w = 0, copy_h = 0;
    long long t_copy0 = rk_now_us();
    /* The destination is read under the lock and held for the copy: surface_grow may swap the surface's buffer
       while this copy runs (a picture larger than the surface arriving for a surface the client re-targeted). */
    pthread_mutex_lock(&s->lock);
    MppBuffer dbuf = s->priv_buf; int dhs = s->hstride, dvs = s->vstride;
    if (dbuf) mpp_buffer_inc_ref(dbuf);
    /* our write fence for THIS picture is on the buffer (see "write fence"): the copy waits for nothing, and releases
       the fence afterwards only if it is still that one (the surface may be re-targeted during the copy) */
    uint32_t fid = s->vg_fence;
    bool fenced = fid && tagged && s->vg_gen == pgen, busy = s->vg_busy;
    int snap = -1;                               /* fenced through a sync file: the readers to wait for (this thread closes it) */
    if (fenced && s->vg_snap1) { snap = s->vg_snap1 - 1; s->vg_snap1 = 0; }
    if (tagged && pgen != s->gen) {              /* re-targeted since the check above: the new picture's fence may
                                                    already be on the buffer, and this copy would wait on it */
        pthread_mutex_unlock(&s->lock);
        if (snap >= 0) close(snap);
        if (dbuf) mpp_buffer_put(dbuf);
        LOG("assign_mpp_frame: surface=0x%x output for an earlier picture (gen %u, surface now %u) dropped",
            (unsigned)sid, pgen, s->gen);
        mpp_frame_deinit(&frame);
        return;
    }
    pthread_mutex_unlock(&s->lock);
    /* an imported surface: the copy writes the client's dma-buf, which wants its CPU access announced (MPP's fd of
       the buffer is valid while we hold dbuf) */
    int sync_fd = (dbuf && s->imported) ? mpp_buffer_get_fd(dbuf) : -1;
    bool live = c->fence_on;                     /* where fences can exist; else 4.5.0's path */
    long long readers_us = -1;
    bool own_wait = false;                       /* this copy waited for its own buffer's readers (no RGA in-fence) */
    if (fenced && snap >= 0) {
        /* fenced through a sync file because GPU jobs still read the buffer at attach: wait for exactly those.  They
           were submitted before our fence existed, so none can wait on a fence this thread signals later; the bound
           is a safety net (counted, and logged by fence_release_all). */
        long long t0 = rk_now_us();
        if (!sync_file_wait(snap, FENCE_READER_MS)) {
            c->fence_sfcut++;
            fence_release_all(c, d, ctx_id_of(d, c));
            if (!sync_file_wait(snap, FENCE_READER_MS2) && c->fence_sfcut <= 5)
                LOG("assign_mpp_frame: surface=0x%x readers still busy %d ms after releasing our fences: writing anyway", (unsigned)sid, FENCE_READER_MS2);
        }
        readers_us = rk_now_us() - t0;
        close(snap);
    } else if (fenced) {
        /* nothing to wait for: vgem attached the fence only because the buffer was quiescent, and GPU readers
           submitted since are queued behind it */
    } else if (live && dbuf && (s->imported || s->pre_exported)) {
        /* An unfenced write into a buffer the client holds (the attach was busy, or this surface has no fence): wait
           for the buffer's GPU readers, but with a bound -- a reader may itself wait on one of our fences on another
           buffer, which only this thread signals, after this copy (the cycle in the rules above, measured as a 10 s
           stall).  DMA_BUF_IOCTL_SYNC START would wait unbounded, so in fence mode the wait is a poll(); past the
           limit our pending fences are released and the write goes on.  The sync END after the copy stays. */
        int wfd = mpp_buffer_get_fd(dbuf);
        if (!dmabuf_idle_wait(wfd, FENCE_READER_MS)) {
            fence_release_all(c, d, ctx_id_of(d, c));
            if (!dmabuf_idle_wait(wfd, FENCE_READER_MS2) && c->fence_cycle <= 5)
                LOG("assign_mpp_frame: surface=0x%x still busy %d ms after releasing our fences: writing anyway", (unsigned)sid, FENCE_READER_MS2);
        }
    } else if (dbuf && !s->imported && !s->pre_exported) {
        /* The surface's own buffer, which the client may have exported (mpv, Firefox): a GPU job of the compositor
           or of the client's own GL can still be reading the picture this surface held before.  Mesa's Panfrost
           driver puts a READ fence on a shared buffer with each job that reads it, and a writer has to wait for it:
           the CPU repack and memcpy never did, and the RGA lane's in-fence holds nothing back (rga_read_fence).  With
           mpv --vo=dmabuf-wayland under KWin a 10-bit 4K60 picture was shown as two pictures, the older one at the
           top left, the newer one on the right side and at the bottom (2026-12-22).  Bounded, COPY_READER_MS per routed picture, because out_lock is held and
           EndPicture waits with it (without the output thread a client's drain routes several pictures per hold);
           none of our fences is on this buffer, and a reader that waits on one of ours on another buffer is cut off
           by the bound.  Past it the copy writes anyway.  The RGA gets no in-fence here: this wait is the only one.
           While waiting this thread counts as one of the surface's waiters: a DestroySurfaces from a decoder that
           took the surface meanwhile does not take this out_lock.  Not for a surface exported before its first
           decode (Chromium, GStreamer; they keep the 7.0.0 path): Chromium holds its VA lock across EndPicture, so
           beside an AV1 decoder in fence mode on the same page the wait could sit behind our own write fence until
           the bound. */
        own_wait = true;
        int wfd = mpp_buffer_get_fd(dbuf);
        if (!dmabuf_idle_wait(wfd, 0)) {
            pthread_mutex_lock(&s->lock);
            bool gone = s->dying || (tagged && pgen != s->gen);
            if (!gone) s->waiters++;
            pthread_mutex_unlock(&s->lock);
            long long t0 = rk_now_us();
            bool late = !gone && !dmabuf_idle_wait(wfd, COPY_READER_MS);
            readers_us = rk_now_us() - t0;
            if (!gone) {
                pthread_mutex_lock(&s->lock);
                gone = s->dying || (tagged && pgen != s->gen);
                if (--s->waiters == 0 && s->dying) pthread_cond_broadcast(&s->cond);
                pthread_mutex_unlock(&s->lock);
            }
            if (gone) {                          /* re-targeted by another decoder, or destroyed, meanwhile: stale */
                mpp_buffer_put(dbuf);
                LOG("assign_mpp_frame: surface=0x%x re-targeted or destroyed during the wait for its readers (gen %u): dropped",
                    (unsigned)sid, pgen);
                mpp_frame_deinit(&frame);
                return;
            }
            if (late) {
                static unsigned nlate;
                unsigned n = __atomic_add_fetch(&nlate, 1, __ATOMIC_RELAXED);
                if (n <= 5 || n % 100 == 0)
                    LOG("assign_mpp_frame: surface=0x%x its buffer still busy after %lld us: writing anyway (%u so far)",
                        (unsigned)sid, readers_us, n);
            }
        }
    } else import_cpu_access(sync_fd, true);
    /* no RGA in-fence while fenced, nor for a buffer the client holds in fence mode (the wait above did it): it could
       be one of our own; nor where this copy waited for its own buffer's readers itself. */
    bool no_infence = fenced || (live && (s->imported || s->pre_exported)) || own_wait;
    int copied = rk_copy_into_surface(frame, s, sid, dbuf, dhs, dvs, no_infence, &copy_w, &copy_h);
    import_cpu_access(sync_fd, false);
    if (dbuf) mpp_buffer_put(dbuf);
    long long t_copy1 = rk_now_us();
    mpp_frame_deinit(&frame);
    if (fenced) {                                /* the picture is in the buffer (or never will be): the GPU may read it */
        pthread_mutex_lock(&s->lock);
        if (s->vg_fence == fid && s->vg_gen == pgen) fence_signal_locked(s, NULL);   /* and not a newer picture's fence */
        pthread_mutex_unlock(&s->lock);
    }

    pthread_mutex_lock(&s->lock);
    if (tagged && pgen != s->gen) {              /* re-targeted during the copy: the new picture's output will follow */
        pthread_mutex_unlock(&s->lock);
        LOG("assign_mpp_frame: surface=0x%x re-targeted during the copy (gen %u, now %u): not marked decoded",
            (unsigned)sid, pgen, s->gen);
        return;
    }
    s->frame  = NULL;
    s->fmt    = ffmt;
    if (MPP_FRAME_FMT_IS_YUV_10BIT(ffmt) != s->rt_10bit)
        LOG("assign_mpp_frame: WARNING surface=0x%x created as %d-bit but decoded frame is %d-bit — "
            "a client that exported before decode holds a stale descriptor",
            sid, s->rt_10bit ? 10 : 8, MPP_FRAME_FMT_IS_YUV_10BIT(ffmt) ? 10 : 8);
    /* The size of what the copy wrote: clamped there, never beyond the exported layout.  0 = the copy wrote nothing
       (an imported surface and a picture of the other bit depth): the surface must not take the size of a picture
       it does not hold -- vaGetImage, vaDeriveImage and the export size their reads and descriptions from it. */
    if (fwidth  > 0 && copy_w > 0) s->width   = copy_w;
    if (fheight > 0 && copy_h > 0) s->height  = copy_h;
    if (copied < 0) s->decode_failed = true;     /* decoded below, so that a waiter returns -- with an error */
    /* hstride/vstride are deliberately NOT updated from the MPP frame: they
       describe the layout already handed to the client by ExportSurfaceHandle.
       Changing them would desynchronise the importer's view of the buffer.
       The copy above re-strides into this fixed layout. */
    s->decoded  = true;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    char rbuf[32] = "";                          /* a sync-file-fenced copy, or a copy into a surface's own buffer that
                                                    found it busy: how long it waited for the readers */
    if (readers_us >= 0) snprintf(rbuf, sizeof rbuf, " readers_us=%lld", readers_us);
    LOG("assign_mpp_frame: surface=0x%x prime_fd=%d MPP %dx%d stride=%dx%d fmt=0x%x mode=0x%x copied=%d copy_us=%lld%s%s",
        (unsigned)sid, s->prime_fd, fwidth, fheight, fhs, fvs, (unsigned)ffmt, fmode, copied, t_copy1 - t_copy0, rbuf, fenced ? " fenced" : busy ? " unfenced-busy" : "");
}

/* Output thread.  It blocks in MPP's output queue (MPP_SET_OUTPUT_TIMEOUT) and routes every frame as soon as MPP
 * emits it, under out_lock; vaSyncSurface then only waits on the surface's condition variable (event-driven, no 1 ms
 * poll), and no thread ever blocks inside MPP while holding out_lock -- a blocking wait under out_lock starved the AV1
 * submit thread and EndPicture of that lock (3 s sync timeout with ffmpeg's DRM-map path).  While it runs it is the
 * only caller of decode_get_frame.  RKVA_SYNC_POLL=1 keeps the old way (callers drain, sync polls every 1 ms). */
static int sync_poll_mode(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RKVA_SYNC_POLL"); v = (e && e[0] == '1') ? 1 : 0; }
    return v;
}
typedef struct { RKContext *c; RKDriver *d; } RkOutArg;
static void *out_thread_main(void *arg) {
    RKContext *c = ((RkOutArg *)arg)->c;
    RKDriver  *d = ((RkOutArg *)arg)->d;
    free(arg);
    while (!__atomic_load_n(&c->out_stop, __ATOMIC_ACQUIRE)) {
        MppFrame f = NULL;
        MPP_RET r = c->mpi->decode_get_frame(c->mpp, &f);   /* blocks up to the output timeout */
        if (r == MPP_OK && f) {
            pthread_mutex_lock(&c->out_lock);
            assign_mpp_frame(f, c, d);
            pthread_mutex_unlock(&c->out_lock);
        } else if (r != MPP_OK && r != MPP_ERR_TIMEOUT) {
            usleep(1000);                                     /* unexpected error: do not spin */
        }
        /* write-fence watchdog: AV1 decoders only (no other codec attaches fences), every 100 ms (its limit is
           500 ms), under out_lock like every routing: DestroySurfaces frees a surface's fence and lock holding it */
        if (c->fence_on) {
            long long now = rk_now_us();
            if (now - c->fence_sweep_us >= 100000) {
                c->fence_sweep_us = now;
                pthread_mutex_lock(&c->out_lock);
                fence_sweep(c, d, ctx_id_of(d, c));
                pthread_mutex_unlock(&c->out_lock);
            }
        }
    }
    return NULL;
}
static void out_thread_start(RKContext *c, RKDriver *d) {
    if (sync_poll_mode() || c->out_started) return;
    MppPollType to = 20;                                      /* ms; bounds how long a stop request waits */
    if (c->mpi->control(c->mpp, MPP_SET_OUTPUT_TIMEOUT, (MppParam)&to) != MPP_OK) { LOG("output thread: MPP refused the output timeout, polling"); return; }
    RkOutArg *a = malloc(sizeof *a);
    if (!a) goto fail;
    a->c = c; a->d = d;
    c->out_stop = false;
    if (pthread_create(&c->out_thread, NULL, out_thread_main, a) != 0) { free(a); goto fail; }
    c->out_started = true;
    return;
fail:
    to = MPP_POLL_NON_BLOCK;
    c->mpi->control(c->mpp, MPP_SET_OUTPUT_TIMEOUT, (MppParam)&to);
    LOG("output thread: not started, polling");
}
/* Caller must NOT hold out_lock (the thread takes it). */
static void out_thread_stop(RKContext *c) {
    if (!c->out_started) return;
    __atomic_store_n(&c->out_stop, true, __ATOMIC_RELEASE);
    pthread_join(c->out_thread, NULL);
    c->out_started = false; c->out_stop = false;
    /* back to non-blocking at once: a vaSyncSurface that now takes the polling branch calls decode_get_frame under
       out_lock and must not wait up to the thread's 20 ms in MPP there */
    MppPollType nb = MPP_POLL_NON_BLOCK;
    c->mpi->control(c->mpp, MPP_SET_OUTPUT_TIMEOUT, (MppParam)&nb);
}

/* The PTS a packet carries: the target surface in the low word, its generation (bumped at every BeginPicture) in the
   high word, so assign_mpp_frame can drop an output that arrives after the client re-targeted the surface. */
static RK_S64 rk_surface_pts(RKDriver *d, VASurfaceID sid) {
    RKSurface *t = surface_by_id(d, sid);
    uint32_t gen = t ? __atomic_load_n(&t->gen, __ATOMIC_RELAXED) : 0;
    return (RK_S64)(((uint64_t)gen << 32) | (uint64_t)sid);
}

/* Does the client hand over pic_init_qp_minus26 with QpBdOffsetY added?  ffmpeg does (h264_ps.c adds
   6 * (bit_depth_luma - 8) to init_qp and vaapi_h264.c sends init_qp - 26; its NVDEC backend subtracts it again, the
   VA-API one does not), so every ffmpeg-based client (ffmpeg, mpv, Firefox, Kodi) sends High 10 streams with an initial
   QP 12 too high.  Chromium and GStreamer send the coded value.  The bitstream value cannot be told from the number
   alone, so the client is recognised: Chromium's GPU process (or its out-of-process video decoder) by its command
   line, GStreamer by its symbols, and everything else is taken for ffmpeg.  RKVA_H264_INITQP=coded|ffmpeg overrides. */
static bool h264_client_adds_qp_bd_offset(void)
{
    static int v = -1;                                          /* published once, after the decision is final */
    if (v >= 0) return v == 1;
    int r = 1;
    const char *e = getenv("RKVA_H264_INITQP");
    if (e && !strcmp(e, "coded"))       r = 0;
    else if (e && !strcmp(e, "ffmpeg")) r = 1;
    else {
        if (e && *e) LOG("h264: RKVA_H264_INITQP=%s not understood (coded|ffmpeg): recognising the client instead", e);
        if (dlsym(RTLD_DEFAULT, "gst_init")) r = 0;             /* GStreamer in the process */
        FILE *f = fopen("/proc/self/cmdline", "rb");
        if (f) {
            char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
            for (size_t i = 0; i < n; i++) if (buf[i] == 0) buf[i] = ' ';
            buf[n] = 0;
            if (strstr(buf, "--type=gpu-process") ||            /* Chromium / Chrome GPU process */
                strstr(buf, "--utility-sub-type=media.mojom.")) /* Chromium out-of-process video decoder */
                r = 0;
        }
    }
    LOG("h264: client treated as %s for pic_init_qp (High 10)", r ? "ffmpeg-style (QpBdOffset added)" : "coded value");
    __atomic_store_n(&v, r, __ATOMIC_RELEASE);
    return r == 1;
}

/* Build Annex B bitstream from VA-API buffers and send to MPP */
static VAStatus do_h264_decode(RKContext *c, RKDriver *d)
{
    /* gather slice data */
    uint8_t *pkt_data = NULL;
    size_t   pkt_cap  = 0;
    size_t   pkt_sz   = 0;

#define PKT_APPEND(ptr, len) do {                           \
    size_t _l = (len);                                      \
    if (pkt_sz + _l > pkt_cap) {                           \
        pkt_cap = (pkt_sz + _l) * 2 + 4096;               \
        uint8_t *_n = realloc(pkt_data, pkt_cap);          \
        if (!_n) { free(pkt_data); return VA_STATUS_ERROR_ALLOCATION_FAILED; } \
        pkt_data = _n;                                      \
    }                                                       \
    memcpy(pkt_data + pkt_sz, (ptr), _l);                 \
    pkt_sz += _l;                                          \
} while (0)

    /* Classify the picture: is it an IDR (SPS+PPS go ahead of it)?  And what do
       the slices say the PPS reference-count defaults are?  An override-free P/B
       slice inherits the PPS defaults, and ffmpeg's per-slice active counts are
       then exactly those defaults -- the only place VA-API lets us see them. */
    bool is_idr = false, seen_first = false;
    int pps_id = 0;
    const VAPictureParameterBufferH264 *hpp = &c->last_pp;
    const VASliceParameterBufferH264 *last_sp = NULL;
    int learned_l0 = c->h264_l0_minus1, learned_l1 = c->h264_l1_minus1;
    for (int i = 0; i < c->n_pending; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (!b) continue;
        if (b->type == VASliceParameterBufferType) { last_sp = b->size >= sizeof *last_sp ? (const VASliceParameterBufferH264 *)b->data : NULL; continue; }
        if (b->type != VASliceDataBufferType) continue;
        const uint8_t *nal = (const uint8_t *)b->data;
        size_t len = (size_t)b->size * b->num_elements;
        if (!len) continue;
        if (!seen_first) {
            is_idr = ((nal[0] & 0x1F) == 5); seen_first = true;
            int id = h264_peek_pps_id(nal, len);
            if (id >= 0) pps_id = id;
        }
        int st5 = -1;
        if (h264_peek_ref_override(nal, len, hpp, &st5) == 0 && last_sp) {
            learned_l0 = last_sp->num_ref_idx_l0_active_minus1;
            if (st5 == 1) learned_l1 = last_sp->num_ref_idx_l1_active_minus1;
        }
    }
    if (learned_l0 != c->h264_l0_minus1 || learned_l1 != c->h264_l1_minus1) {
        LOG("do_h264_decode: PPS num_ref_idx defaults learned from an override-free slice: "
            "L0 %d -> %d, L1 %d -> %d (re-emitting PPS)",
            c->h264_l0_minus1 + 1, learned_l0 + 1, c->h264_l1_minus1 + 1, learned_l1 + 1);
        c->h264_l0_minus1 = learned_l0; c->h264_l1_minus1 = learned_l1;
    }

    /* Field pictures (see the context fields): a second field keeps the surface state BeginPicture would have reset,
       and does not join the decode queue.  If the picture BeginPicture took for a second field is not one (not a
       field, or the same parity as the first), it is a new picture: reset the surface now. */
    const bool is_field = hpp->pic_fields.bits.field_pic_flag;
    const uint32_t parity = hpp->CurrPic.flags & (VA_PICTURE_H264_TOP_FIELD | VA_PICTURE_H264_BOTTOM_FIELD);
    bool second_field = c->h264_second_field;
    if (second_field && (!is_field || parity == c->h264_field_parity || hpp->frame_num != c->h264_field_frame_num)) {
        LOG("do_h264_decode: surface=0x%x expected a second field but got %s: treating it as a new picture",
            (unsigned)c->render_target, !is_field ? "a frame" : parity == c->h264_field_parity ? "the same parity" : "another frame_num");
        second_field = false;
        RKSurface *s = surface_by_id(d, c->render_target);
        if (s) {
            pthread_mutex_lock(&s->lock);
            s->decoded = false;                    /* ctx_id already names this context (the first field set it) */
            s->decode_failed = false;
            if (++s->gen == 0) s->gen = 1;
            pthread_cond_broadcast(&s->cond);
            pthread_mutex_unlock(&s->lock);
        }
    }
    c->h264_second_field = false;
    c->h264_expect_second_field = is_field && !second_field;
    c->h264_field_sid = c->render_target;
    c->h264_field_parity = parity;
    c->h264_field_frame_num = hpp->frame_num;
    if (getenv("RKVA_TRACE_H264") && (is_idr || !c->sps_sent))
        LOG("h264 sps/pps: poc_type=%u log2_poc_lsb=%u frame_mbs_only=%u direct8x8=%u gaps_allowed=%u log2_mfn=%u "
            "num_ref_frames=%u | entropy=%u weighted_pred=%u bipred_idc=%u t8x8=%u deblock_ctrl=%u pps_l0=%d pps_l1=%d",
            hpp->seq_fields.bits.pic_order_cnt_type, hpp->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 + 4,
            hpp->seq_fields.bits.frame_mbs_only_flag, hpp->seq_fields.bits.direct_8x8_inference_flag,
            hpp->seq_fields.bits.gaps_in_frame_num_value_allowed_flag, hpp->seq_fields.bits.log2_max_frame_num_minus4 + 4,
            (unsigned)hpp->num_ref_frames, hpp->pic_fields.bits.entropy_coding_mode_flag,
            hpp->pic_fields.bits.weighted_pred_flag, hpp->pic_fields.bits.weighted_bipred_idc,
            hpp->pic_fields.bits.transform_8x8_mode_flag, hpp->pic_fields.bits.deblocking_filter_control_present_flag,
            c->h264_l0_minus1 + 1, c->h264_l1_minus1 + 1);

    /* SPS before every IDR (or first frame).  The PPS is built for every picture -- its id, the flags VA-API
       carries per picture (entropy mode, weighted prediction, QP offsets, transform_8x8), the scaling lists and
       the learned reference-count defaults -- and sent whenever it differs from the one MPP has: a stream may use
       several PPS ids, or change a PPS between pictures, and a PPS update does not disturb the DPB (unlike an SPS
       re-activation, which flushes it). */
    {
        uint8_t hdr[2048];                 /* a PPS with eight explicit scaling lists is ~440 B, and the writer reserves 2x for escaping */
        if (is_idr || !c->sps_sent) {
            int n = h264_write_sps(hdr, sizeof(hdr), &c->last_pp,
                                   profile_idc(c->profile));
            if (n > 0) { PKT_APPEND(hdr, (size_t)n); }
        }
        int qp_off = 0;
        if (c->last_pp.bit_depth_luma_minus8) {
            /* The value itself settles it when it can: for 10-bit a coded pic_init_qp_minus26 is at most 25 and an
               ffmpeg-style one (coded + 12) at least -26, so above 25 proves ffmpeg-style and below -26 proves coded. */
            int bd = 6 * c->last_pp.bit_depth_luma_minus8, v = c->last_pp.pic_init_qp_minus26;
            bool adds = h264_client_adds_qp_bd_offset();
            if (v > 25) adds = true; else if (v < -26) adds = false;
            if (adds != h264_client_adds_qp_bd_offset() && !c->h264_initqp_warned) {
                c->h264_initqp_warned = true;
                LOG("h264: pic_init_qp_minus26=%d can only be %s: overriding the client guess for this context", v,
                    adds ? "ffmpeg-style (offset added)" : "the coded value");
            }
            qp_off = adds ? bd : 0;
        }
        int n = h264_write_pps(hdr, sizeof(hdr), &c->last_pp, pps_id, c->have_iq ? &c->last_iq : NULL, qp_off,
                               c->h264_l0_minus1, c->h264_l1_minus1);
        if (n <= 0) LOG("do_h264_decode: PPS could not be written (%d): the picture goes out with the previous one", n);
        bool differs = n > 0 && (n != c->h264_pps_last_len || memcmp(hdr, c->h264_pps_last, (size_t)n) != 0);
        if (n > 0 && (is_idr || !c->sps_sent || differs)) {
            PKT_APPEND(hdr, (size_t)n);
            if (differs && c->sps_sent && !is_idr)
                LOG("do_h264_decode: PPS changed (id %d%s): re-sent", pps_id,
                    c->have_iq && !h264_iq_is_flat(&c->last_iq) ? ", scaling lists" : "");
            memcpy(c->h264_pps_last, hdr, (size_t)n); c->h264_pps_last_len = n;
        }
        c->sps_sent = true;
    }

    /* append each slice with Annex B start code.  The client's slice buffer can end with trailing_zero_8bits
       (ffmpeg hands over the NAL up to the next start code, and a 4-byte start code leaves its first zero on the
       previous NAL).  Those zeros are not part of the NAL: a software decoder ignores them, but the hardware parses a
       CAVLC slice wrongly with them (every CAVLC multi-slice vector: BA1_FT_C, BASQP1, the CVFI/CVNLFI Sony fields).
       The RBSP ends with a stop bit, so the last real byte is never zero. */
    static const uint8_t sc[4] = {0x00, 0x00, 0x00, 0x01};
    for (int i = 0; i < c->n_pending; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (!b || b->type != VASliceDataBufferType) continue;
        size_t len = (size_t)b->size * b->num_elements;
        const uint8_t *p = (const uint8_t *)b->data;
        while (len > 2 && p[len - 1] == 0) len--;
        PKT_APPEND(sc, 4);
        PKT_APPEND(p, len);
    }
#undef PKT_APPEND

    if (!pkt_sz) {
        LOG("do_h264_decode: no slice data, marking surface 0x%x decoded",
            (unsigned)c->render_target);
        free(pkt_data);
        RKSurface *tgt = surface_by_id(d, c->render_target);
        if (tgt) {
            pthread_mutex_lock(&tgt->lock);
            tgt->decoded = true;
            pthread_cond_broadcast(&tgt->cond);
            pthread_mutex_unlock(&tgt->lock);
        }
        return VA_STATUS_SUCCESS;
    }

    /* Pre-drain: consume frames MPP already has ready from previous packets */
    pthread_mutex_lock(&c->out_lock);
    {
        MppFrame f = NULL;
        while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &f) == MPP_OK && f) {
            assign_mpp_frame(f, c, d);
            f = NULL;
        }
    }

    /* Enqueue this surface for PTS-routing fallback, exactly as the generic
     * path does.  H.264 used to skip the queue and fall back to render_target,
     * which is only correct when output order matches submit order: with
     * B-frames a decoded picture would land in whichever surface was submitted
     * most recently, producing ghosted frames. */
    if (!second_field) {
        c->decode_queue[c->dq_tail] = c->render_target;
        c->dq_tail = (c->dq_tail + 1) & 63;
    }
    pthread_mutex_unlock(&c->out_lock);
    if (!second_field) zc_track(d, c, c->render_target);   /* zero-copy evidence: a field pair is one picture */

    /* Debug valve: RKVA_DUMP_H264=<path> appends every assembled H.264 packet so
       `ffmpeg -f h264 -i <path> -f null -` (or a hybrid with the original's
       SPS/PPS) can judge our parameter sets before MPP has to. */
    { const char *dump = getenv("RKVA_DUMP_H264");
      if (dump) { FILE *df = fopen(dump, "ab"); if (df) { fwrite(pkt_data, 1, pkt_sz, df); fclose(df); } } }
    LOG("do_h264_decode: sending %zu bytes target=0x%x", pkt_sz, (unsigned)c->render_target);
    MppPacket pkt = NULL;
    mpp_packet_init(&pkt, pkt_data, pkt_sz);
    mpp_packet_set_length(pkt, pkt_sz);
    mpp_packet_set_pts(pkt, rk_surface_pts(d, c->render_target));

    /* MPP_ERR_BUFFER_FULL is backpressure, not a stream error: the decoder's
       input queue is full because output frames have not been drained yet.
       Drain the output queue and retry rather than discarding the packet. */
    MPP_RET ret = MPP_OK;
    for (int attempt = 0; attempt < 200; attempt++) {
        ret = c->mpi->decode_put_packet(c->mpp, pkt);
        if (ret == MPP_OK || ret != MPP_ERR_BUFFER_FULL)
            break;
        MppFrame df = NULL;
        pthread_mutex_lock(&c->out_lock);
        while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &df) == MPP_OK && df) {
            assign_mpp_frame(df, c, d);
            df = NULL;
        }
        pthread_mutex_unlock(&c->out_lock);
        usleep(500);
    }
    mpp_packet_deinit(&pkt);
    free(pkt_data);

    if (ret != MPP_OK) {
        LOG("decode_put_packet failed after retries: %d", ret);
        /* undo enqueue, as the generic path does, and only if our entry is still the newest */
        pthread_mutex_lock(&c->out_lock);
        int last = (c->dq_tail - 1) & 63;
        if (c->dq_tail != c->dq_head && c->decode_queue[last] == c->render_target)
            c->dq_tail = last;
        pthread_mutex_unlock(&c->out_lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    /* Do NOT block waiting for THIS surface to come out.  With B-frames MPP
       cannot emit it until later frames have been submitted, so the wait always
       runs to its limit: 100 tries x 1ms = ~100ms per frame, i.e. ~10fps, and
       1080p ends up decoding SLOWER than 4K.  Measured on a 1080p29.97 stream
       with has_b_frames=2: 0.56x realtime, versus 4.5x in software.
       Waiting is vaSyncSurface's job, and rk_SyncSurface() already drains MPP
       with a 3s deadline.  Here, just collect whatever is already available. */
    MppFrame frame = NULL;
    pthread_mutex_lock(&c->out_lock);
    while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &frame) == MPP_OK && frame) {
        assign_mpp_frame(frame, c, d);
        frame = NULL;
    }
    pthread_mutex_unlock(&c->out_lock);

    return VA_STATUS_SUCCESS;
}

/* Return false for VP9 altref / non-displayed frames (show_frame=0).
 * These are decoded by MPP internally as references but never output via
 * decode_get_frame — polling for them stalls the thread for the full timeout.
 * VP9 uncompressed header layout (MSB-first):
 *   [7:6] frame_marker=0b10  [5] profile_low  [4] profile_high
 *   profile≠3: [3] show_existing  [2] frame_type  [1] show_frame
 *   profile=3:  [3] reserved       [2] show_existing [1] frame_type [0] show_frame */
static bool vp9_show_frame(const uint8_t *data, size_t len)
{
    if (!data || len < 1) return true;
    uint8_t b = data[0];
    if ((b >> 6) != 2) return true;                   /* bad frame_marker, assume shown */
    int profile = ((b >> 5) & 1) | (((b >> 4) & 1) << 1);
    if (profile != 3) {
        if ((b >> 3) & 1) return true;                /* show_existing_frame */
        return (b >> 1) & 1;                          /* show_frame */
    } else {
        if ((b >> 2) & 1) return true;                /* show_existing_frame (profile 3) */
        return b & 1;                                 /* show_frame (profile 3) */
    }
}

/* For VP9 / HEVC / AV1: slice data is already a complete coded picture */
static VAStatus do_generic_decode(RKContext *c, RKDriver *d)
{
    uint8_t *pkt_data = NULL;
    size_t   pkt_sz   = 0;
    size_t   pkt_cap  = 0;

#define PKT_APPEND(ptr, len) do {                           \
    size_t _l = (len);                                      \
    if (pkt_sz + _l > pkt_cap) {                           \
        pkt_cap = (pkt_sz + _l) * 2 + 4096;               \
        uint8_t *_n = realloc(pkt_data, pkt_cap);          \
        if (!_n) { free(pkt_data); return VA_STATUS_ERROR_ALLOCATION_FAILED; } \
        pkt_data = _n;                                      \
    }                                                       \
    memcpy(pkt_data + pkt_sz, (ptr), _l);                 \
    pkt_sz += _l;                                          \
} while (0)

    /* HEVC (Deep Ink phase 1.5): MPP is a bitstream decoder and VA-API never
       hands us the VPS/SPS/PPS bytes -- only the parsed fields.  Re-synthesise
       them (hevc.c) ahead of the slices on every IRAP (and the first frame),
       and give each slice NALU its Annex B start code.  Without this MPP
       parsed nothing and returned zero-filled buffers: the solid green. */
    bool hevc = (c->coding == MPP_VIDEO_CodingHEVC);
    int  n_slices = 0;
    for (int i = 0; i < c->n_pending; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (b && b->type == VASliceDataBufferType) n_slices++;
    }
    if (hevc && n_slices) {
        const VAPictureParameterBufferHEVC *hp = &c->last_pp_hevc;
        bool irap = hp->slice_parsing_fields.bits.RapPicFlag;
        /* Streams whose SPS carried short-term sets or long-term entries: the slices refer to them by index, and
           VA-API does not carry the tables, so every independent slice header is rewritten below with the set
           built from pp->ReferenceFrames, and the SPS we send declares none (3.5.0 sent a dummy set and left the
           slices alone: a slice that picked an SPS set was then misparsed and the decoder stalled, KI-5). */
        bool rewrite_rps = hp->num_short_term_ref_pic_sets > 0 || hp->num_long_term_ref_pic_sps > 0;
        /* the PPS id the slices name: the PPS below is sent under it */
        int pps_id = 0;
        for (int i = 0; i < c->n_pending; i++) {
            RKBuffer *b = buffer_by_id(d, c->pending[i]);
            if (!b || b->type != VASliceDataBufferType) continue;
            int id = hevc_peek_pps_id((const uint8_t *)b->data, (size_t)b->size * b->num_elements);
            if (id >= 0) pps_id = id;
            break;
        }
        uint8_t hdr[8192];                 /* the PPS writer reserves twice its ~2.9 KB worst case for escaping */
        int n;
        if (irap || !c->sps_sent) {
            int main10 = hp->bit_depth_luma_minus8 > 0;
            n = hevc_write_vps(hdr, sizeof(hdr), hp, main10);                 if (n > 0) PKT_APPEND(hdr, (size_t)n);
            n = hevc_write_sps(hdr, sizeof(hdr), hp, main10);                 if (n > 0) PKT_APPEND(hdr, (size_t)n);
            c->hevc_pps_last_len = 0;                                         /* a new SPS: the PPS goes with it */
            c->sps_sent = true;
            LOG("do_hevc: VPS/SPS synthesised (%zu bytes) %dx%d main10=%d irap=%d sps_sets=%u lt_sps=%u (rewrite=%d) st_rps_bits=%u",
                pkt_sz, hp->pic_width_in_luma_samples, hp->pic_height_in_luma_samples,
                main10, (int)irap, (unsigned)hp->num_short_term_ref_pic_sets, (unsigned)hp->num_long_term_ref_pic_sps,
                (int)rewrite_rps, (unsigned)hp->st_rps_bits);
        }
        /* The PPS is built for every picture -- its id, the per-picture flags VA-API carries and the scaling lists --
           and sent whenever it differs from the one MPP has (a PPS change between pictures does not disturb the DPB). */
        bool iq_usable = c->have_iq_hevc && hevc_iq_usable(&c->last_iq_hevc);
        if (hp->pic_fields.bits.scaling_list_enabled_flag && c->have_iq_hevc && !iq_usable && !c->hevc_iq_warned) {
            c->hevc_iq_warned = true;
            LOG("do_hevc: the client's scaling lists contain a zero entry: the picture goes out with the default lists");
        }
        n = hevc_write_pps(hdr, sizeof(hdr), hp, pps_id, iq_usable ? &c->last_iq_hevc : NULL);
        if (n <= 0) {
            /* Only a PPS outside the standard ends here (more tiles than the client's arrays hold).  The previous
               PPS would decode a wrong picture without an error: refuse the picture, as for a slice that cannot be
               rewritten below. */
            LOG("do_hevc: PPS could not be written (%d): picture refused", n);
            free(pkt_data);
            c->sps_sent = false;               /* what this packet held never reaches MPP: the next picture sends it */
            RKSurface *tgt = surface_by_id(d, c->render_target);
            if (tgt) { pthread_mutex_lock(&tgt->lock); tgt->decoded = true; pthread_cond_broadcast(&tgt->cond); pthread_mutex_unlock(&tgt->lock); }
            return VA_STATUS_ERROR_DECODING_ERROR;
        }
        bool differs = n != c->hevc_pps_last_len || memcmp(hdr, c->hevc_pps_last, (size_t)n) != 0;
        if (differs) {
            PKT_APPEND(hdr, (size_t)n);
            if (c->hevc_pps_last_len) LOG("do_hevc: PPS changed (id %d%s): re-sent", pps_id,
                                          hp->pic_fields.bits.scaling_list_enabled_flag && iq_usable ? ", scaling lists" : "");
            memcpy(c->hevc_pps_last, hdr, (size_t)n); c->hevc_pps_last_len = n;
        }
        c->hevc_rewrite_rps = rewrite_rps;
    }
    static const uint8_t hevc_sc[4] = {0x00, 0x00, 0x00, 0x01};
    const VASliceParameterBufferHEVC *hsp = NULL;
    uint8_t *rew = NULL; size_t rew_cap = 0;
    for (int i = 0; i < c->n_pending; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (!b) continue;
        if (hevc && b->type == VASliceParameterBufferType) { hsp = b->size >= sizeof *hsp ? (const VASliceParameterBufferHEVC *)b->data : NULL; continue; }
        if (b->type != VASliceDataBufferType) continue;
        size_t blen = (size_t)b->size * b->num_elements;
        if (hevc) PKT_APPEND(hevc_sc, 4);
        if (hevc && c->hevc_rewrite_rps && hsp) {
            size_t need = (size_t)hsp->slice_data_byte_offset * 2 + 1024;      /* the escaped header, generously */
            if (need > rew_cap) { free(rew); rew = malloc(need); rew_cap = rew ? need : 0; }
            size_t data_start = 0;
            int n = rew ? hevc_rewrite_slice_rps((const uint8_t *)b->data, blen, &c->last_pp_hevc, hsp->RefPicList,
                                                 hsp->slice_data_byte_offset, rew, rew_cap, &data_start) : -1;
            if (n > 0) { PKT_APPEND(rew, (size_t)n); PKT_APPEND((const uint8_t *)b->data + data_start, blen - data_start); continue; }
            if (n < 0) {
                /* The original slice against the SPS we send (no sets) would decode with wrong references or stall
                   the decoder: refuse the picture instead; the client drops it or falls back to software. */
                if (!c->hevc_rewrite_warned) {
                    LOG("do_hevc: slice RPS rewrite failed (nal type %d, data offset %u): picture refused",
                        (b->data ? ((const uint8_t *)b->data)[0] >> 1 & 0x3F : -1), (unsigned)hsp->slice_data_byte_offset);
                    c->hevc_rewrite_warned = true;
                }
                free(rew); free(pkt_data);
                c->sps_sent = false;           /* what this packet held never reaches MPP: the next picture sends it */
                /* nothing will come out of MPP for this picture: release a client that syncs the surface */
                RKSurface *tgt = surface_by_id(d, c->render_target);
                if (tgt) { pthread_mutex_lock(&tgt->lock); tgt->decoded = true; pthread_cond_broadcast(&tgt->cond); pthread_mutex_unlock(&tgt->lock); }
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }
        PKT_APPEND(b->data, blen);
    }
    free(rew);
#undef PKT_APPEND

    if (!pkt_sz) {
        LOG("do_generic_decode: no slice data, marking surface 0x%x decoded",
            (unsigned)c->render_target);
        free(pkt_data);
        RKSurface *tgt = surface_by_id(d, c->render_target);
        if (tgt) {
            pthread_mutex_lock(&tgt->lock);
            tgt->decoded = true;
            pthread_cond_broadcast(&tgt->cond);
            pthread_mutex_unlock(&tgt->lock);
        }
        return VA_STATUS_SUCCESS;
    }

    /* Detect VP9 altref (show_frame=0): MPP decodes them as references but does
     * NOT output them via decode_get_frame in this environment, so we never
     * poll/block for them — see the is_hidden handling after decode_put_packet. */
    bool is_hidden = (c->coding == MPP_VIDEO_CodingVP9) &&
                     !vp9_show_frame(pkt_data, pkt_sz);
    /* For the zero-copy evidence only: will the client show this picture?  A VP8 altref is hidden as well, and the
       frame tag says so (bit 4 of its first byte) -- where the client sends the frame with its tag: Chromium does
       (slice_data_offset = the first partition's offset, 3 or 10 bytes in).  FFmpeg cuts the header off
       (slice_data_offset 0), and VA-API's VP8 parameters do not carry the bit: such a picture counts as shown.
       What is done with a hidden VP8 frame otherwise (queue, MPP's output) is not touched. */
    bool zc_shown = !is_hidden;
    if (c->coding == MPP_VIDEO_CodingVP8) {
        for (int i = 0; i < c->n_pending; i++) {
            RKBuffer *b = buffer_by_id(d, c->pending[i]);
            if (!b || b->type != VASliceParameterBufferType || b->size < sizeof(VASliceParameterBufferVP8)) continue;
            if (((const VASliceParameterBufferVP8 *)b->data)->slice_data_offset >= 3) zc_shown = (pkt_data[0] >> 4) & 1;
            break;
        }
    }

    /* Pre-drain: consume any frames MPP already has ready from previous
     * packets.  Keyframes that timed out in the previous EndPicture poll
     * window land here at the start of the next call. */
    pthread_mutex_lock(&c->out_lock);
    {
        MppFrame f = NULL;
        while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &f) == MPP_OK && f) {
            assign_mpp_frame(f, c, d);
            f = NULL;
        }
    }

    /* Enqueue this surface into the FIFO decode queue (PTS-routing fallback).
     * Altref frames are skipped: MPP never outputs them, so enqueuing would
     * leave a permanent entry the head can never advance past. */
    if (!is_hidden) {
        c->decode_queue[c->dq_tail] = c->render_target;
        c->dq_tail = (c->dq_tail + 1) & 63;
    }
    pthread_mutex_unlock(&c->out_lock);
    if (zc_shown) zc_track(d, c, c->render_target);     /* zero-copy evidence: the client shows no altref */

    /* Debug valve: RKVA_DUMP_HEVC=<path> appends every assembled HEVC packet
       so `ffmpeg -f hevc -i <path> -f null -` can name a broken syntax element. */
    if (hevc) {
        const char *dump = getenv("RKVA_DUMP_HEVC");
        if (dump) { FILE *df = fopen(dump, "ab"); if (df) { fwrite(pkt_data, 1, pkt_sz, df); fclose(df); } }
    }
    LOG("do_generic_decode: sending %zu bytes to MPP (coding=%d) target=0x%x%s",
        pkt_sz, (int)c->coding, (unsigned)c->render_target,
        is_hidden ? " [altref]" : "");
    MppPacket pkt = NULL;
    mpp_packet_init(&pkt, pkt_data, pkt_sz);
    mpp_packet_set_length(pkt, pkt_sz);
    mpp_packet_set_pts(pkt, rk_surface_pts(d, c->render_target));

    /* MPP_ERR_BUFFER_FULL is backpressure, not a stream error: the decoder's
       input queue is full because output frames have not been drained yet.
       Drain the output queue and retry rather than discarding the packet. */
    MPP_RET ret = MPP_OK;
    for (int attempt = 0; attempt < 200; attempt++) {
        ret = c->mpi->decode_put_packet(c->mpp, pkt);
        if (ret == MPP_OK || ret != MPP_ERR_BUFFER_FULL)
            break;
        MppFrame df = NULL;
        pthread_mutex_lock(&c->out_lock);
        while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &df) == MPP_OK && df) {
            assign_mpp_frame(df, c, d);
            df = NULL;
        }
        pthread_mutex_unlock(&c->out_lock);
        usleep(500);
    }
    mpp_packet_deinit(&pkt);
    free(pkt_data);

    if (ret != MPP_OK) {
        LOG("decode_put_packet failed after retries: %d", ret);
        if (!is_hidden) {                                  /* undo enqueue */
            /* Only if our entry is still the newest: a retry-loop drain here or in vaSyncSurface may already
               have popped it, and stepping the tail back past the head would make the queue look 63 deep. */
            pthread_mutex_lock(&c->out_lock);
            int last = (c->dq_tail - 1) & 63;
            if (c->dq_tail != c->dq_head && c->decode_queue[last] == c->render_target)
                c->dq_tail = last;
            pthread_mutex_unlock(&c->out_lock);
        }
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    /* Altref frames (show_frame=0): MPP decodes them internally as references
     * but never outputs them via decode_get_frame here, and ffmpeg never syncs
     * or displays a hidden frame directly.  So do NOT poll — that would block
     * the decode thread for the whole poll window per altref, accumulating
     * latency until Firefox's pipeline underruns (NS_ERROR_DOM_MEDIA_FATAL_ERR).
     * Just mark the surface decoded immediately; its permanent prime_fd stays
     * valid (placeholder content) so ExportSurfaceHandle always succeeds. */
    if (is_hidden) {
        RKSurface *tgt = surface_by_id(d, c->render_target);
        if (tgt) {
            pthread_mutex_lock(&tgt->lock);
            tgt->decoded = true;
            pthread_cond_broadcast(&tgt->cond);
            pthread_mutex_unlock(&tgt->lock);
        }
        return VA_STATUS_SUCCESS;
    }

    /* Do NOT poll here — return immediately so Firefox's decode thread is never
     * stalled. 4K keyframes (835KB) can take >1.6s in MPP; blocking EndPicture
     * for that long freezes Firefox's media pipeline and triggers NS_ERROR at
     * DASH segment boundaries. SyncSurface already has a drain loop and is the
     * correct place to wait for the decoded frame. */
    return VA_STATUS_SUCCESS;
}


/* ============================================================================================================
 * AV1 (av1.c re-serialises the headers; this is the submit policy)
 *
 * MPP needs refresh_frame_flags in the frame header; VA-API never carries it.  The next picture's ref_frame_map
 * reveals which slots the previous picture took, so a picture is held back until its successor arrives.  If the
 * client syncs the held picture first (FFmpeg does, every frame), it is decoded at once with refresh_frame_flags =
 * 0 — a correct picture that leaves MPP's references untouched — and decoded again with the real mask when the
 * successor shows it was a reference (measured bit-exact either way, tests/av1).  Hidden frames (show_frame = 0)
 * are followed by a synthesised show_existing_frame of a slot they refreshed, so MPP outputs the picture for the
 * client's surface; the client never sends show_existing to a VA driver.
 * ============================================================================================================ */

/* Deferred refresh (needs an MPP speaking protocol 2 of mpp_rkva.h, RK3588 only): the early decode of a picture the
   client synced before its successor arrived carries an 'H' padding OBU with a token, and MPP keeps the picture with the
   slot state it would have saved; when the successor reveals refresh_frame_flags, a 'C' padding OBU (mask, token) stores
   it into those slots.  Without it the picture is decoded a second time with the real mask (one extra av1d job per
   shown reference frame, the 4K60 bottleneck in Firefox).  The MPP entry points are weak references: against an MPP
   without them (any stock build) they are NULL and the driver keeps its re-decode.  MPP ignores the commands until
   mpp_av1d_rkva_enable() accepted them on that decoder (CreateContext).  RKVA_AV1_NO_DEFER=1 forces the re-decode. */
static int av1_defer_state = -1;
static pthread_once_t av1_defer_once = PTHREAD_ONCE_INIT;
static void av1_defer_probe(void) {
    int v = mpp_av1d_rkva_deferred_refresh ? (int)mpp_av1d_rkva_deferred_refresh() : -1;
    bool off = getenv("RKVA_AV1_NO_DEFER") != NULL;
    av1_defer_state = (v == RKVA_MPP_PROTOCOL && mpp_av1d_rkva_enable && !off) ? 1 : 0;
    if (v < 0)       LOG("av1: deferred refresh off (this MPP lacks it: early-synced pictures are decoded twice)");
    else if (v == 0) LOG("av1: deferred refresh off (MPP has it, not for this SoC)");
    else             LOG("av1: deferred refresh %s (MPP protocol %d, driver needs %d%s)", av1_defer_state ? "available" : "off",
                         v, RKVA_MPP_PROTOCOL, off ? ", RKVA_AV1_NO_DEFER set" : "");
}
static bool av1_defer_ok(void) { pthread_once(&av1_defer_once, av1_defer_probe); return av1_defer_state == 1; }
/* The private padding OBU MPP's patched av1d understands: payload "RKVA", command, then one or two argument bytes
   ('H' token, 'C' mask token). */
static size_t av1_write_rkva(uint8_t *dst, char cmd, uint8_t a, int nb, uint8_t b) {
    static const uint8_t magic[4] = { 'R', 'K', 'V', 'A' };
    size_t pl = 4 + 1 + 1 + (nb > 1 ? 1 : 0);
    dst[0] = (uint8_t)((15 << 3) | 0x02); dst[1] = (uint8_t)pl;   /* OBU_PADDING, has_size_field */
    memcpy(dst + 2, magic, 4); dst[6] = (uint8_t)cmd; dst[7] = a;
    if (nb > 1) dst[8] = b;
    return 2 + pl;
}

/* A synthesised show_existing_frame header, closed with a temporal delimiter.  MPP's av1d splitter (av1d_split_frame)
   ends a FRAME_HEADER OBU only when the next frame header or temporal delimiter arrives (tile groups may follow it), so a
   bare show_existing packet sat in its stream buffer until the client's NEXT picture was put, and then went out under
   that packet's PTS.  A client that syncs the hidden picture before submitting another one (Firefox, FFmpeg's download
   path) waited out the 3 s deadline: "Failed to sync surface" at the first 5-picture temporal unit of a 4K60 YouTube
   stream.  The trailing delimiter makes the splitter emit the header at once, with its own PTS; the delimiter itself
   is a no-op at the start of the next packet. */
static size_t av1_show_existing_closed(const GstAV1SequenceHeaderOBU *seq, int slot, uint8_t frame_type, uint8_t *dst, size_t cap) {
    size_t n = av1_write_show_existing(seq, slot, frame_type, dst, cap);
    if (!n || n + 2 > cap) return n;
    dst[n++] = (uint8_t)((2 << 3) | 0x02);   /* OBU_TEMPORAL_DELIMITER, has_size_field */
    dst[n++] = 0;
    return n;
}

static void av1_slots_store(RKContext *c, uint8_t mask, VASurfaceID sid, uint32_t gen) {
    for (int i = 0; i < 8; i++) if (mask & (1u << i)) { c->av1_mslot[i] = sid; c->av1_mslot_gen[i] = gen; }
}

static void av1_mark_decoded(RKDriver *d, VASurfaceID sid) {
    RKSurface *t = surface_by_id(d, sid);
    if (!t) return;
    pthread_mutex_lock(&t->lock); t->decoded = true; pthread_cond_broadcast(&t->cond); pthread_mutex_unlock(&t->lock);
}

/* Same, but only while the surface still holds the picture of generation `gen` (checked under its lock). */
static void av1_mark_decoded_gen(RKDriver *d, VASurfaceID sid, uint32_t gen) {
    RKSurface *t = surface_by_id(d, sid);
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    if (t->gen == gen) { t->decoded = true; pthread_cond_broadcast(&t->cond); }
    pthread_mutex_unlock(&t->lock);
}

/* Send one packet (pts = the surface its output belongs to); enqueue that surface in the FIFO when `enqueue`.
 *
 * The packet is queued for the context's submit thread, which feeds MPP and absorbs MPP_ERR_BUFFER_FULL.  MPP's AV1
 * input queue holds 3 packets; a temporal unit with several hidden pictures (each followed by a show_existing header)
 * used to block the client's EndPicture until the hardware had decoded earlier pictures -- 17 + 12 ms inside one
 * Firefox decode call on the YouTube BBB 4K60 stream, which Firefox counts as a late decode, and after 16 of those it
 * abandons hardware decoding.  MPP still sees its packets one at a time, in order, exactly as before. */
typedef struct RkPkt { struct RkPkt *next; size_t len; VASurfaceID sid; RK_S64 pts; uint8_t *data; uint8_t inl[]; } RkPkt;
/* data is inl[] (small packets copied in) or a heap buffer the queue owns (av1_put_take) */
static void rk_pkt_free(RkPkt *k) { if (k->data != k->inl) free(k->data); free(k); }
/* Bound on the queue: deep enough that a temporal unit of hidden pictures never waits, shallow enough that a client
   which never syncs (ffmpeg -hwaccel_output_format vaapi -f null) is held to the hardware's pace instead of queueing
   the whole stream in memory and having it dropped at DestroyContext. */
#define RK_SUB_MAX 16

static void *av1_submit_thread(void *arg) {
    RKContext *c = arg;
    RKDriver  *d = NULL;
    for (;;) {
        pthread_mutex_lock(&c->sub_lock);
        while (!c->sub_head && !c->sub_stop) pthread_cond_wait(&c->sub_cv, &c->sub_lock);
        RkPkt *k = c->sub_head;
        if (!k) { pthread_mutex_unlock(&c->sub_lock); break; }           /* stop requested and nothing left */
        if (c->sub_stop) {                                               /* teardown: drop what is left */
            while (k) { RkPkt *n = k->next; rk_pkt_free(k); k = n; }
            c->sub_head = c->sub_tail = NULL; c->sub_count = 0;
            pthread_cond_broadcast(&c->sub_room);
            pthread_mutex_unlock(&c->sub_lock);
            break;
        }
        pthread_mutex_unlock(&c->sub_lock);
        d = (RKDriver *)c->sub_drv;
        MppPacket pkt = NULL;
        mpp_packet_init(&pkt, k->data, k->len);
        mpp_packet_set_length(pkt, k->len);
        mpp_packet_set_pts(pkt, k->pts);
        MPP_RET ret = MPP_OK;
        long long t_put0 = rk_now_us(); int attempts = 0;
        for (int attempt = 0; attempt < 4000 && !__atomic_load_n(&c->sub_stop, __ATOMIC_ACQUIRE); attempt++) {
            attempts = attempt + 1;
            ret = c->mpi->decode_put_packet(c->mpp, pkt);
            if (ret == MPP_OK || ret != MPP_ERR_BUFFER_FULL) break;
            MppFrame df = NULL;
            pthread_mutex_lock(&c->out_lock);
            while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &df) == MPP_OK && df) { assign_mpp_frame(df, c, d); df = NULL; }
            pthread_mutex_unlock(&c->out_lock);
            usleep(500);
        }
        mpp_packet_deinit(&pkt);
        LOG("av1_put: surface=0x%x %zu bytes put in %lld us (%d attempts)", (unsigned)k->sid, k->len, rk_now_us() - t_put0, attempts);
        if (ret != MPP_OK && !__atomic_load_n(&c->sub_stop, __ATOMIC_ACQUIRE)) {
            /* nothing will come out for this packet: release a waiter, but only if the surface still holds the picture
               the packet was for (not after the client re-targeted it), and under out_lock like every routing */
            LOG("av1_put: decode_put_packet failed: %d", ret);
            pthread_mutex_lock(&c->out_lock);
            av1_mark_decoded_gen(d, k->sid, (uint32_t)((uint64_t)k->pts >> 32));
            /* (a hidden KEY goes in two packets with the same generation: if only the first is refused, its fence is
               released before the second's copy -- at worst one stale band, never a hang) */
            fence_signal_gen(d, k->sid, (uint32_t)((uint64_t)k->pts >> 32), "its packet was refused");
            pthread_mutex_unlock(&c->out_lock);
        }
        pthread_mutex_lock(&c->sub_lock);
        c->sub_head = k->next; if (!c->sub_head) c->sub_tail = NULL;
        c->sub_count--;
        pthread_cond_signal(&c->sub_room);
        pthread_mutex_unlock(&c->sub_lock);
        rk_pkt_free(k);
    }
    return NULL;
}

/* Stop the submit thread (pending packets are dropped).  Caller must NOT hold out_lock: the thread takes it. */
static void av1_submit_stop(RKContext *c) {
    if (!c->sub_started) return;
    pthread_mutex_lock(&c->sub_lock); __atomic_store_n(&c->sub_stop, true, __ATOMIC_RELEASE); pthread_cond_signal(&c->sub_cv); pthread_mutex_unlock(&c->sub_lock);
    pthread_join(c->sub_thread, NULL);
    pthread_cond_destroy(&c->sub_room); pthread_cond_destroy(&c->sub_cv); pthread_mutex_destroy(&c->sub_lock);
    c->sub_started = false; c->sub_stop = false; c->sub_head = c->sub_tail = NULL; c->sub_count = 0;
}

static VAStatus av1_queue_pkt(RKContext *c, RKDriver *d, RkPkt *k, VASurfaceID sid, uint32_t gen, bool enqueue) {
    k->next = NULL; k->sid = sid; k->pts = (RK_S64)(((uint64_t)gen << 32) | (uint64_t)sid);
    if (!c->sub_started) {
        c->sub_drv = d;
        pthread_mutex_init(&c->sub_lock, NULL); pthread_cond_init(&c->sub_cv, NULL); pthread_cond_init(&c->sub_room, NULL);
        c->sub_stop = false; c->sub_head = c->sub_tail = NULL; c->sub_count = 0;
        if (pthread_create(&c->sub_thread, NULL, av1_submit_thread, c) != 0) {
            pthread_cond_destroy(&c->sub_room); pthread_cond_destroy(&c->sub_cv); pthread_mutex_destroy(&c->sub_lock); rk_pkt_free(k);
            LOG("av1_put: cannot start the submit thread");
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        c->sub_started = true;
    }
    pthread_mutex_lock(&c->out_lock);
    { MppFrame f = NULL; while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &f) == MPP_OK && f) { assign_mpp_frame(f, c, d); f = NULL; } }
    if (enqueue) { c->decode_queue[c->dq_tail] = sid; c->dq_tail = (c->dq_tail + 1) & 63; }
    pthread_mutex_unlock(&c->out_lock);
    pthread_mutex_lock(&c->sub_lock);
    while (c->sub_count >= RK_SUB_MAX && !c->sub_stop) pthread_cond_wait(&c->sub_room, &c->sub_lock);
    if (c->sub_tail) c->sub_tail->next = k; else c->sub_head = k;
    c->sub_tail = k; c->sub_count++;
    pthread_cond_signal(&c->sub_cv);
    pthread_mutex_unlock(&c->sub_lock);
    return VA_STATUS_SUCCESS;
}
/* Small packets (show_existing, commit): copied into the queue entry. */
static VAStatus av1_put(RKContext *c, RKDriver *d, uint8_t *data, size_t len, VASurfaceID sid, uint32_t gen, bool enqueue) {
    RkPkt *k = malloc(sizeof *k + len);
    if (!k) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    k->len = len; k->data = k->inl; memcpy(k->inl, data, len);
    return av1_queue_pkt(c, d, k, sid, gen, enqueue);
}
/* A heap buffer (a frame OBU, tens of KB at 4K): the queue takes ownership instead of copying it again; freed after
   the put, or here on failure. */
static VAStatus av1_put_take(RKContext *c, RKDriver *d, uint8_t *data, size_t len, VASurfaceID sid, uint32_t gen, bool enqueue) {
    RkPkt *k = malloc(sizeof *k);
    if (!k) { free(data); return VA_STATUS_ERROR_ALLOCATION_FAILED; }
    k->len = len; k->data = data;
    return av1_queue_pkt(c, d, k, sid, gen, enqueue);
}

/* Decode the held picture with refresh_frame_flags = mask.  forced_only: this is the early (mask 0) decode. */
static VAStatus av1_submit(RKContext *c, RKDriver *d, uint8_t mask, bool force_show) {
    typeof(c->av1_pending) *p = &c->av1_pending;
    const VADecPictureParameterBufferAV1 *pp = &p->pp;
    Av1RefInfo refs[8];
    for (int i = 0; i < 8; i++) {
        RKSurface *rs = (pp->ref_frame_map[i] != VA_INVALID_SURFACE) ? surface_by_id(d, pp->ref_frame_map[i]) : NULL;
        if (rs && rs->av1.valid) refs[i] = rs->av1; else { memset(&refs[i], 0, sizeof refs[i]); av1_gm_identity(refs[i].gm); }
    }
    bool hidden = !pp->pic_info_fields.bits.show_frame;
    size_t cap = p->tiles_len + 65536 + 4 * (size_t)p->ntiles + 64;
    uint8_t *buf = malloc(cap);
    if (!buf) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    size_t n = 0;
    bool seq_new = !c->av1_seq_sent || !av1_seq_matches(pp, &c->av1_seq);
    if (seq_new) {
        c->av1_seq_sent = false;                  /* sent once this packet is handed over, below */
        if (av1_seq_from_va(pp, &c->av1_seq) < 0) { LOG("av1: unsupported sequence (profile/depth/chroma, or an order-hint width out of range)"); free(buf); return VA_STATUS_ERROR_UNSUPPORTED_PROFILE; }
        size_t sn = av1_write_seq_obu(&c->av1_seq, buf, cap);
        if (!sn) { free(buf); return VA_STATUS_ERROR_DECODING_ERROR; }
        n += sn;
        LOG("av1: sequence header %zu bytes (%ux%u %d-bit)", sn, c->av1_seq.max_frame_width_minus_1 + 1, c->av1_seq.max_frame_height_minus_1 + 1, c->av1_seq.bit_depth);
    }
    GstAV1FrameHeaderOBU fh;
    /* an early-synced HIDDEN picture: the client wants its pixels now (it is showing it via show_existing), so decode it
       as a shown frame with refresh_frame_flags = 0 — same picture, nothing refreshed; the real (hidden) header follows
       later if the successor shows it was a reference */
    if (force_show) hidden = false;
    bool resub = p->forced;                       /* second submission: the slot refresh only, the picture was output already */
    if (av1_frame_from_va(pp, &c->av1_seq, refs, mask, &fh) < 0) { LOG("av1: frame uses an unsupported feature (superres/large-scale tile/intra-only refresh/switch frame) or a header field is out of range"); free(buf); return VA_STATUS_ERROR_DECODING_ERROR; }
    if (force_show && !fh.show_frame) {
        fh.show_frame = 1; fh.showable_frame = 0;
        /* a hidden KEY shown early would refresh every slot (shown KEY semantics): decode it as INTRA_ONLY instead —
           identical intra coding, refresh 0 */
        if (fh.frame_type == GST_AV1_KEY_FRAME) fh.frame_type = GST_AV1_INTRA_ONLY_FRAME;
    }
    /* MPP decodes the re-submission again; its output must never reach the client's surface (it can land after the
       picture the client already read, and the second decode of a frame is not always identical: Chromium 48delayed
       frames 302/366).  A hidden frame refreshes its slots and outputs nothing. */
    if (resub && fh.show_frame) { fh.show_frame = 0; fh.showable_frame = 1; hidden = true; }
    if (getenv("RKVA_AV1_NO_GRAIN")) fh.film_grain_params.apply_grain = 0;   /* experiment switch: send frames without film grain */
    /* early decode of a shown, non-key picture: ask MPP to hold it, so the slot refresh can be committed without a
       second decode (hidden pictures shown early and converted KEYs keep the re-decode: their headers differ) */
    bool hold = force_show && !resub && mask == 0 && pp->pic_info_fields.bits.show_frame && fh.frame_type != GST_AV1_KEY_FRAME && c->av1_defer;
    uint8_t token = (uint8_t)(c->rkva_token + 1);
    if (hold) n += av1_write_rkva(buf + n, 'H', token, 1, 0);
    size_t fn = av1_write_frame_obu(&fh, &c->av1_seq, p->tiles, p->ntiles, buf + n, cap - n);
    if (!fn) { LOG("av1: frame header write failed"); free(buf); return VA_STATUS_ERROR_DECODING_ERROR; }
    n += fn;
    bool will_output = !resub && (!hidden || mask != 0);   /* hidden + a slot = shown via show_existing below */
    LOG("av1: submit surface=0x%x type=%u show=%u mask=0x%02x tiles=%d bytes=%zu%s%s%s", (unsigned)p->surface, fh.frame_type, fh.show_frame, mask, p->ntiles, n, p->forced ? " (re-submit)" : "", force_show ? " (forced early)" : "", hold ? " (held)" : "");
    const char *dump = getenv("RKVA_DUMP_AV1");
    if (dump) { FILE *df = fopen(dump, "ab"); if (df) { fwrite(buf, 1, n, df); fclose(df); } }
    VAStatus st = av1_put_take(c, d, buf, n, p->out_surface, p->out_gen, !hidden);
    buf = NULL;                                   /* owned by the submit queue now */
    if (seq_new && st == VA_STATUS_SUCCESS) c->av1_seq_sent = c->av1_seq_ever = true;
    if (st == VA_STATUS_SUCCESS && !resub && hidden && mask && fh.frame_type == GST_AV1_KEY_FRAME) {
        /* A hidden KEY frame (libaom forward keyframes, Chromium 48delayed): show_existing of a KEY makes the decoder
           refresh every slot and reset — the stream only does that when it really shows it later.  For the client's
           copy decode the same tiles again as a shown INTRA_ONLY frame with refresh_frame_flags = 0: identical intra
           coding, no reference side effects. */
        GstAV1FrameHeaderOBU fi = fh; fi.frame_type = GST_AV1_INTRA_ONLY_FRAME; fi.show_frame = 1; fi.showable_frame = 0; fi.refresh_frame_flags = 0;
        size_t cap2 = p->tiles_len + 65536 + 4 * (size_t)p->ntiles + 64; uint8_t *b2 = malloc(cap2);
        size_t n2 = b2 ? av1_write_frame_obu(&fi, &c->av1_seq, p->tiles, p->ntiles, b2, cap2) : 0;
        if (!n2) { LOG("av1: hidden KEY: intra-only copy header write failed"); free(b2); free(buf); return VA_STATUS_ERROR_DECODING_ERROR; }
        LOG("av1: hidden KEY surface=0x%x: output copy as shown INTRA_ONLY (%zu bytes)", (unsigned)p->surface, n2);
        if (dump) { FILE *df = fopen(dump, "ab"); if (df) { fwrite(b2, 1, n2, df); fclose(df); } }
        st = av1_put_take(c, d, b2, n2, p->out_surface, p->out_gen, true);
    } else if (st == VA_STATUS_SUCCESS && !resub && hidden && mask) {
        uint8_t se[64]; size_t sn = av1_show_existing_closed(&c->av1_seq, __builtin_ctz(mask), fh.frame_type, se, sizeof se);
        if (sn) { if (dump) { FILE *df = fopen(dump, "ab"); if (df) { fwrite(se, 1, sn, df); fclose(df); } } st = av1_put(c, d, se, sn, p->out_surface, p->out_gen, true); }
    }
    free(buf);
    if (st != VA_STATUS_SUCCESS) return st;
    if (hold) { p->held = true; p->hold_token = token; c->rkva_token = token; }
    if (!will_output && !resub) { av1_mark_decoded(d, p->out_surface); fence_signal_gen(d, p->out_surface, p->out_gen, "hidden picture, no output"); }   /* nothing will ever come out for it */
    if (p->out_surface != p->surface) av1_mark_decoded(d, p->surface);   /* film grain: the reconstruct surface is never read */
    RKSurface *me = surface_by_id(d, p->ref_surface);
    if (me) { av1_ref_from_frame(pp, &fh, &me->av1); me->av1_mask = mask; }
    av1_slots_store(c, fh.refresh_frame_flags, p->ref_surface, p->ref_gen);   /* what MPP's slots now hold */
    return VA_STATUS_SUCCESS;
}

/* The successor's ref_frame_map tells which slots the held picture took. */
static uint8_t av1_mask_from_successor(const VADecPictureParameterBufferAV1 *next, VASurfaceID held) {
    uint8_t m = 0;
    for (int i = 0; i < 8; i++) if (next->ref_frame_map[i] == held) m |= (uint8_t)(1u << i);
    return m;
}

static VAStatus av1_resolve_pending(RKContext *c, RKDriver *d, const VADecPictureParameterBufferAV1 *next) {
    typeof(c->av1_pending) *p = &c->av1_pending;
    if (!p->valid) return VA_STATUS_SUCCESS;
    uint8_t mask = next ? av1_mask_from_successor(next, p->ref_surface) : 0;
    VAStatus st = VA_STATUS_SUCCESS;
    if (p->forced && p->held) {                                        /* MPP holds the early decode: commit its slots */
        uint8_t cb[16]; size_t cn = av1_write_rkva(cb, 'C', mask, 2, p->hold_token);
        LOG("av1: commit surface=0x%x mask=0x%02x (held, no re-decode)", (unsigned)p->surface, mask);
        st = av1_put(c, d, cb, cn, p->out_surface, p->out_gen, false);
        RKSurface *me = surface_by_id(d, p->ref_surface);
        if (st == VA_STATUS_SUCCESS && me) me->av1_mask = mask;
        if (st == VA_STATUS_SUCCESS) av1_slots_store(c, mask, p->ref_surface, p->ref_gen);
    } else if (!p->forced || mask) st = av1_submit(c, d, mask, false);  /* forced + mask 0: the early decode was final */
    if (st != VA_STATUS_SUCCESS) { av1_mark_decoded(d, p->surface); if (p->out_surface != p->surface) av1_mark_decoded(d, p->out_surface); fence_signal_gen(d, p->out_surface, p->out_gen, "submit failed"); }
    else { RKSurface *me = surface_by_id(d, p->ref_surface); if (me) me->av1_mask = 0; }
    p->valid = false; p->forced = false; p->held = false;
    return st;
}

/* vaSyncSurface on the held picture: decode it now with refresh_frame_flags = 0. */
static void av1_force_pending(RKContext *c, RKDriver *d, VASurfaceID sid) {
    typeof(c->av1_pending) *p = &c->av1_pending;
    if (!p->valid || (p->surface != sid && p->ref_surface != sid && p->out_surface != sid)) return;   /* cheap pre-check; re-checked under the lock */
    pthread_mutex_lock(&c->av1_lock);
    if (p->valid && !p->forced && (p->surface == sid || p->ref_surface == sid || p->out_surface == sid)) {
        LOG("av1: early sync of surface 0x%x — decoding with refresh_frame_flags=0 first", (unsigned)sid);
        long long t_f0 = rk_now_us();
        if (av1_submit(c, d, 0, true) == VA_STATUS_SUCCESS) p->forced = true;
        else {                                   /* nothing will come out: release whoever waits on these surfaces */
            av1_mark_decoded(d, p->surface);
            if (p->out_surface != p->surface) av1_mark_decoded(d, p->out_surface);
            fence_signal_gen(d, p->out_surface, p->out_gen, "early submit failed");
        }
        LOG("av1: early submit took %lld us", rk_now_us() - t_f0);
    }
    pthread_mutex_unlock(&c->av1_lock);
}

/* A refused picture: nothing will come out of MPP for it, so release whoever syncs its surfaces (BeginPicture armed
   the render target; film grain arms the display surface too) instead of making them wait out the 3 s deadline. */
static VAStatus av1_refuse(RKContext *c, RKDriver *d, const VADecPictureParameterBufferAV1 *pp, VAStatus st) {
    av1_mark_decoded(d, c->render_target);
    if (pp && pp->current_display_picture != VA_INVALID_SURFACE && pp->current_display_picture != c->render_target) av1_mark_decoded(d, pp->current_display_picture);
    /* a write fence attached for this picture (do_av1_decode_locked, the same EndPicture) guards nothing now; the only
       fence either surface can carry here is this picture's (the gen bumps released older ones) */
    VASurfaceID fs[2] = { c->render_target, pp ? pp->current_display_picture : VA_INVALID_SURFACE };
    for (int k = 0; k < 2; k++) {
        RKSurface *r = fs[k] != VA_INVALID_SURFACE ? surface_by_id(d, fs[k]) : NULL;
        if (r) { pthread_mutex_lock(&r->lock); fence_signal_locked(r, "decode refused"); pthread_mutex_unlock(&r->lock); }
    }
    return st;
}

/* Give a surface a larger buffer than it was created with: a new placeholder of the picture's size, laid out as
   CreateSurfaces lays them out, swapped in under the surface lock.  The old DMA-BUF stays alive for any client that
   still holds an exported fd of it.  Used when a client decodes an AV1 picture larger than its surfaces (KI-13). */
static bool surface_grow(RKSurface *s, VASurfaceID sid, unsigned w, unsigned h)
{
    unsigned hs = (w + 63u) & ~63u, vs = (h + 15u) & ~15u;
    MppBufferGroup grp = NULL; MppBuffer buf = NULL;
    if (s->imported) return false;               /* the client's own buffer: not ours to replace (the caller's pre_exported test says so too) */
    if (mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM) != MPP_OK ||
        mpp_buffer_get(grp, &buf, (size_t)hs * vs * 3) != MPP_OK) {
        if (buf) mpp_buffer_put(buf);
        if (grp) mpp_buffer_group_put(grp);
        LOG("surface_grow: surface=0x%x %ux%u: placeholder alloc failed", (unsigned)sid, w, h);
        return false;
    }
    int raw_fd = mpp_buffer_get_fd(buf), dup_fd = raw_fd > 0 ? dup(raw_fd) : -1;
    if (dup_fd < 0) { mpp_buffer_put(buf); mpp_buffer_group_put(grp); LOG("surface_grow: surface=0x%x: no fd", (unsigned)sid); return false; }
    pthread_mutex_lock(&s->lock);
    MppBuffer old = s->priv_buf; MppBufferGroup oldg = s->priv_group; int oldfd = s->prime_fd;
    int ohs = s->hstride, ovs = s->vstride;
    s->priv_buf = buf; s->priv_group = grp; s->prime_fd = dup_fd;
    s->hstride = (int)hs; s->vstride = (int)vs;          /* width/height follow the picture when it is copied in */
    pthread_mutex_unlock(&s->lock);
    if (oldfd >= 0) close(oldfd);
    if (old)  mpp_buffer_put(old);                       /* a copy in flight holds its own reference */
    if (oldg) mpp_buffer_group_put(oldg);
    LOG("surface_grow: surface=0x%x layout %dx%d -> %ux%u for a %ux%u picture, prime_fd=%d", (unsigned)sid, ohs, ovs, hs, vs, w, h, dup_fd);
    return true;
}

static VAStatus do_av1_decode_locked(RKContext *c, RKDriver *d) {
    if (!c->have_pp_av1) { LOG("av1: EndPicture without picture parameters"); return av1_refuse(c, d, NULL, VA_STATUS_ERROR_INVALID_PARAMETER); }
    const VADecPictureParameterBufferAV1 *pp = &c->last_pp_av1;
    c->have_pp_av1 = false;
    /* RKVA_HIDE_10BIT: 8- and 10-bit AV1 share one profile, so a client that ignores the RT-format/P010 answers can
       still hand us a 10-bit stream with 8-bit surfaces (ffmpeg's CLI does).  Refuse before MPP sees it. */
    if (hide_10bit() && pp->bit_depth_idx) { LOG("av1: 10-bit stream refused (RKVA_HIDE_10BIT)"); return av1_refuse(c, d, pp, VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT); }
    /* An imported surface is the client's buffer of one bit depth (see rk_copy_into_surface): a picture of the other
       depth could not be written into it.  8- and 10-bit AV1 share one profile, so this is the first place the
       mismatch shows; refuse before MPP decodes it rather than leave the client's buffer silently unwritten. */
    /* With film grain the picture lands on current_display_picture, not on the render target (see below): both are
       looked at. */
    {
        VASurfaceID chk[2] = { c->render_target,
                               pp->current_display_picture != c->render_target ? pp->current_display_picture : VA_INVALID_SURFACE };
        for (int k = 0; k < 2; k++) {
            RKSurface *irt = chk[k] != VA_INVALID_SURFACE ? surface_by_id(d, chk[k]) : NULL;
            if (irt && irt->imported && (pp->bit_depth_idx != 0) != irt->rt_10bit) {
                LOG("av1: %d-bit picture for imported surface 0x%x, which is %s: refused", pp->bit_depth_idx ? 10 : 8,
                    (unsigned)chk[k], irt->rt_10bit ? "P010" : "NV12");
                return av1_refuse(c, d, pp, VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
            }
        }
    }
    /* A picture larger than the surface it is to be decoded into: the client kept its surface pool across a resolution
       increase.  ffmpeg does on an AV1 sequence change (libaom av1-1-b8-03-sizeup: 352x288 surfaces, 1280x720
       pictures): av1dec's get_pixel_format() returns early while the pixel format is unchanged, so ff_get_format --
       which drops and recreates the pool on an H.264/HEVC SPS change -- never runs again (8.0 and 9.1).  MPP would
       decode the picture full size, the copy would crop it, and the client then reads its own picture size out of an
       image sized for the surface -- past the end of it (KI-13: wrong pictures, and ffmpeg crashed in one run of
       several).  A client that exports its decoded surfaces anew for every frame (mpv hwdec=vaapi; Firefox would, but
       recreates its decoder first) reads the new layout from the export, so its surface is given a buffer of the new
       size instead.  A client that downloads through vaGetImage (ffmpeg's transfer path, mpv vaapi-copy) reads an
       image of the old size regardless of what the surface holds, and one that imported its surfaces at creation
       (Chromium, GStreamer: pre_exported) never re-reads the layout: for those the picture is refused, the client
       reports a decode error for it and keeps running (Chromium and GStreamer recreate their surfaces themselves).
       exports_decoded is reset per context (a file played zero-copy must not make the next, copy-back one grow). */
    {
        RKSurface *rt = surface_by_id(d, c->render_target);
        unsigned fw = pp->frame_width_minus1 + 1u, fh = pp->frame_height_minus1 + 1u;
        if (rt && (fw > (unsigned)rt->width || fh > (unsigned)rt->height)) {
            int ow = rt->width, oh = rt->height;
            bool exporter = __atomic_load_n(&d->exports_decoded, __ATOMIC_ACQUIRE) && !rt->pre_exported;
            /* an exporting client reads the layout afresh: grow only when the buffer itself is too small */
            bool fits = fw <= (unsigned)(rt->hstride ? rt->hstride : rt->width) && fh <= (unsigned)(rt->vstride ? rt->vstride : rt->height);
            bool ok = exporter && (fits || surface_grow(rt, c->render_target, fw, fh));
            if (!c->av1_size_warned) { c->av1_size_warned = true;
                LOG("av1: picture %ux%u is larger than its surface 0x%x (%dx%d): %s", fw, fh, (unsigned)c->render_target, ow, oh,
                    ok ? (fits ? "fits the surface's layout, decoded as is" : "surface grown to the picture size") :
                    "refused, the client must recreate its surfaces for the new size"); }
            if (!ok) return av1_refuse(c, d, pp, VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
        }
    }
    /* 1. the previous picture can now be decoded: this one's ref_frame_map shows where it went */
    VAStatus st = av1_resolve_pending(c, d, pp);
    if (st != VA_STATUS_SUCCESS) return av1_refuse(c, d, pp, st);
    /* a shown-existing KEY frame: the client refreshed every slot with the same key surface → MPP must do the same */
    {
        VASurfaceID k = pp->ref_frame_map[0]; bool all = (k != VA_INVALID_SURFACE);
        for (int i = 1; i < 8 && all; i++) all = (pp->ref_frame_map[i] == k);
        RKSurface *ks = all ? surface_by_id(d, k) : NULL;
        if (ks && ks->av1.valid && ks->av1.frame_type == 0 && ks->av1_mask != 0xff && c->av1_seq_ever) {
            int slot = -1;
            for (int i = 0; i < 8 && slot < 0; i++) if (c->av1_mslot[i] == k && c->av1_mslot_gen[i] == ks->gen) slot = i;
            if (slot < 0) {
                LOG("av1: shown-existing KEY surface 0x%x: no MPP slot holds it, show_existing not sent", (unsigned)k);
            } else {
                uint8_t se[64]; size_t sn = av1_show_existing_closed(&c->av1_seq, slot, 0, se, sizeof se);
                LOG("av1: shown-existing KEY surface 0x%x (slot %d) → full refresh", (unsigned)k, slot);
                if (sn && av1_put(c, d, se, sn, k, ks->gen, true) == VA_STATUS_SUCCESS) { ks->av1_mask = 0xff; av1_slots_store(c, 0xff, k, ks->gen); }
            }
        }
    }
    /* 2. collect this picture's tiles: slice parameter elements paired with the slice data buffer that follows them
          (FFmpeg/GStreamer: one pair per tile group; Chromium: one parameter buffer per tile, one data buffer) */
    typeof(c->av1_pending) *p = &c->av1_pending;
    p->valid = false; p->forced = false; p->held = false; p->ntiles = 0; p->tiles_len = 0;
    int data_pos[sizeof c->pending / sizeof c->pending[0]], n_data = 0;   /* at most every pending buffer */
    for (int i = 0; i < c->n_pending; i++) { RKBuffer *b = buffer_by_id(d, c->pending[i]); if (b && b->type == VASliceDataBufferType) data_pos[n_data++] = i; }
    size_t need = 0;
    for (int i = 0; i < c->n_pending; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (!b || b->type != VASliceParameterBufferType) continue;
        if (b->size < sizeof(VASliceParameterBufferAV1)) { LOG("av1: slice parameter buffer too small (%u bytes)", b->size); return av1_refuse(c, d, pp, VA_STATUS_ERROR_INVALID_BUFFER); }
        const VASliceParameterBufferAV1 *sp = (const VASliceParameterBufferAV1 *)b->data;
        for (unsigned e = 0; e < b->num_elements; e++) need += sp[e].slice_data_size;
    }
    if (need + 16 > p->tiles_cap) { uint8_t *nb = realloc(p->tiles_buf, need + 16); if (!nb) return av1_refuse(c, d, pp, VA_STATUS_ERROR_ALLOCATION_FAILED); p->tiles_buf = nb; p->tiles_cap = need + 16; }
    for (int i = 0; i < c->n_pending && p->ntiles < 512; i++) {
        RKBuffer *b = buffer_by_id(d, c->pending[i]);
        if (!b || b->type != VASliceParameterBufferType) continue;
        /* the data buffer that follows these parameters (FFmpeg, GStreamer); otherwise the last one before them
           (Chromium submits the tile data first, then one parameter buffer per tile) */
        int dp = -1; for (int k = 0; k < n_data; k++) if (data_pos[k] > i) { dp = data_pos[k]; break; }
        if (dp < 0) for (int k = n_data - 1; k >= 0; k--) if (data_pos[k] < i) { dp = data_pos[k]; break; }
        RKBuffer *db = dp >= 0 ? buffer_by_id(d, c->pending[dp]) : NULL;
        if (!db) {
            LOG("av1: slice parameters without slice data (%d buffers this picture):", c->n_pending);
            for (int k = 0; k < c->n_pending; k++) { RKBuffer *bk = buffer_by_id(d, c->pending[k]); LOG("av1:   buffer %d type %d size %u x%u", k, bk ? (int)bk->type : -1, bk ? bk->size : 0u, bk ? bk->num_elements : 0u); }
            return av1_refuse(c, d, pp, VA_STATUS_ERROR_INVALID_BUFFER);
        }
        size_t dlen = (size_t)db->size * db->num_elements;
        const VASliceParameterBufferAV1 *sp = (const VASliceParameterBufferAV1 *)b->data;
        for (unsigned e = 0; e < b->num_elements && p->ntiles < 512; e++) {
            if ((size_t)sp[e].slice_data_offset + sp[e].slice_data_size > dlen || sp[e].slice_data_size == 0) { LOG("av1: tile span out of range"); return av1_refuse(c, d, pp, VA_STATUS_ERROR_INVALID_BUFFER); }
            memcpy(p->tiles_buf + p->tiles_len, (const uint8_t *)db->data + sp[e].slice_data_offset, sp[e].slice_data_size);
            p->tiles[p->ntiles].data = NULL; p->tiles[p->ntiles].len = sp[e].slice_data_size;   /* pointer fixed below (realloc-safe) */
            p->tiles_len += sp[e].slice_data_size; p->ntiles++;
        }
    }
    { size_t off = 0; for (int t = 0; t < p->ntiles; t++) { p->tiles[t].data = p->tiles_buf + off; off += p->tiles[t].len; } }
    if (p->ntiles == 0) { LOG("av1: no tiles, marking surface 0x%x decoded", (unsigned)c->render_target); av1_mark_decoded(d, c->render_target); return VA_STATUS_SUCCESS; }
    if (p->ntiles != (int)pp->tile_cols * (int)pp->tile_rows) {   /* a short tile group would send MPP's parser past the packet */
        LOG("av1: %d tiles delivered, header says %u x %u — picture refused", p->ntiles, pp->tile_cols, pp->tile_rows);
        return av1_refuse(c, d, pp, VA_STATUS_ERROR_INVALID_BUFFER);
    }
    p->pp = *pp; p->surface = c->render_target; p->valid = true;
    /* Film grain: VA-API renders the (grained) output into the render target and keeps the un-grained picture in
       pp->current_frame, which is what ref_frame_map points at later.  Slot bookkeeping follows current_frame. */
    p->ref_surface = (pp->current_frame != VA_INVALID_SURFACE && surface_by_id(d, pp->current_frame)) ? pp->current_frame : c->render_target;
    if (p->ref_surface != p->surface) LOG("av1: NOTE render target 0x%x is not current_frame 0x%x", (unsigned)p->surface, (unsigned)p->ref_surface);
    /* Film grain: the client renders into current_frame (its reference copy, reused freely between pictures) and
       reads current_display_picture, where VA-API wants the grained picture.  MPP applies no grain on RK3588 and
       keeps its own references, so the decoded picture goes to the display surface (un-grained, see the docs) and
       the reconstruct surface is only marked decoded.  Arm the display surface so a sync on it waits. */
    p->out_surface = c->render_target;
    if (pp->current_display_picture != VA_INVALID_SURFACE && pp->current_display_picture != c->render_target) {
        RKSurface *ds = surface_by_id(d, pp->current_display_picture);
        if (ds) {
            p->out_surface = pp->current_display_picture;
            MppFrame za, zb;
            pthread_mutex_lock(&ds->lock); ds->decoded = false; ds->decode_failed = false; ds->ctx_id = (VAContextID)(CONTEXT_ID_BASE + (unsigned)(c - d->contexts)); if (++ds->gen == 0) ds->gen = 1; fence_signal_locked(ds, NULL); ds->vg_busy = false; pthread_cond_broadcast(&ds->cond);
            zc_verdict_locked(d, ds, p->out_surface, "before its surface was rendered into again");
            surface_zc_take_locked(ds, &za, &zb); pthread_mutex_unlock(&ds->lock);
            zc_drop2(za, zb);
            LOG("av1: film grain: picture for 0x%x lands on display surface 0x%x", (unsigned)p->surface, (unsigned)p->out_surface);
        }
    }
    { RKSurface *os = surface_by_id(d, p->out_surface); p->out_gen = os ? os->gen : 0; }
    { RKSurface *rs = surface_by_id(d, p->ref_surface); p->ref_gen = rs ? rs->gen : 0; }
    /* write fence (RKVA_FENCE) on the surface the picture lands on, before anything can be submitted for it */
    fence_attach(c, d, ctx_id_of(d, c), p->out_surface);
    /* 3. a shown KEY frame refreshes every slot by definition: no need to wait */
    if (pp->pic_info_fields.bits.frame_type == 0 && pp->pic_info_fields.bits.show_frame) {
        st = av1_submit(c, d, 0xff, false); p->valid = false; return st == VA_STATUS_SUCCESS ? st : av1_refuse(c, d, pp, st);
    }
    return VA_STATUS_SUCCESS;                                          /* held until the next picture (or a sync) */
}

static VAStatus do_av1_decode(RKContext *c, RKDriver *d) {
    pthread_mutex_lock(&c->av1_lock);
    VAStatus st = do_av1_decode_locked(c, d);
    pthread_mutex_unlock(&c->av1_lock);
    return st;
}

/* AV1 pacing.  With the submit thread, EndPicture returns before MPP has even received the picture.  A client that
 * waits on its pictures (vaSyncSurface, or vaExportSurfaceHandle after decoding: FFmpeg, mpv, Firefox) never sees the
 * difference.  Chromium does: it calls vaSyncSurface only on a surface it has not rendered into yet (once, when it
 * imports the surface) and then samples each picture's dma-buf whenever it composites it, relying on the decode being
 * done by then.  When it decodes ahead (start, seek, loop) the submit queue ran up to 16 pictures (~180 ms at 4K)
 * ahead of MPP's output, and it showed the surface's previous picture, or zeros (green) on a surface's first use.
 * So until a context's client has waited on a picture it rendered, and again after PACE_AFTER pictures without such
 * a wait, EndPicture returns only once the picture from RKVA_PACE (default 2) pictures earlier is in its surface: at
 * most that many pictures in flight, about what 3.0.0 had from MPP's own input back-pressure.  AV1 only: the other
 * codecs still feed MPP from EndPicture, which blocks on MPP's input queue as in 3.0.0.  The wait holds no driver lock
 * (never move it under av1_lock or out_lock: the submit and output threads need both to finish the picture), is capped
 * at PACE_CAP_MS (PACE_CAP_START_MS for a decoder's first pictures; Chromium holds its process-wide VA lock across
 * vaEndPicture), and ends early when the surface is
 * re-targeted (gen), destroyed (dying) or the decoder destroyed (life).  Without the output thread (RKVA_SYNC_POLL=1,
 * or it failed to start) the waiter drains MPP itself, 1 ms apart, as vaSyncSurface does in that mode. */
static int pace_depth(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RKVA_PACE"); int n = e ? atoi(e) : 2; v = n < 0 ? 0 : n > 7 ? 7 : n; }
    return v;
}
/* the client waited on (or re-exported) a surface that context cid rendered into */
static void pace_note_wait(RKDriver *d, VAContextID cid) {
    RKContext *c = context_by_id(d, cid);
    if (!c || c->coding != MPP_VIDEO_CodingAV1) return;
    __atomic_store_n(&c->start_left, 0, __ATOMIC_RELAXED);   /* it waits on its own pictures: no start window either */
    if (__atomic_exchange_n(&c->pics_since_wait, 0, __ATOMIC_RELAXED) > PACE_AFTER && pace_depth())
        LOG("pace: context 0x%x: the client waits on its pictures: pacing off", cid);
}
static bool mono_past(const struct timespec *dl) {
    struct timespec n; clock_gettime(CLOCK_MONOTONIC, &n);
    return n.tv_sec > dl->tv_sec || (n.tv_sec == dl->tv_sec && n.tv_nsec >= dl->tv_nsec);
}
/* Wait (holding no driver lock) until surface sid, as of generation gen, is decoded; at most cap_ms.  Returns the time
   waited; *late = the cap was hit. */
static long long pace_wait(RKContext *c, RKDriver *d, VASurfaceID sid, uint32_t gen, long cap_ms, bool *late) {
    *late = false;
    RKSurface *w = surface_by_id(d, sid);
    if (!w || gen == 0) return 0;              /* gen 0: the surface was gone when it was recorded */
    unsigned life = __atomic_load_n(&c->life, __ATOMIC_ACQUIRE);
    bool poll = !c->out_started;               /* no output thread: nobody else drains MPP */
    struct timespec dl; clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_nsec += cap_ms * 1000000L; while (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    long long t0 = rk_now_us();
    pthread_mutex_lock(&w->lock);
    if (w->dying) { pthread_mutex_unlock(&w->lock); return 0; }
    w->waiters++;                              /* DestroySurfaces waits for us before it destroys w->cond */
    for (;;) {
        if (w->decoded || w->dying || w->gen != gen || __atomic_load_n(&c->life, __ATOMIC_ACQUIRE) != life) break;
        if (mono_past(&dl)) { *late = true; break; }
        if (!poll) { pthread_cond_clockwait(&w->cond, &w->lock, CLOCK_MONOTONIC, &dl); continue; }
        pthread_mutex_unlock(&w->lock);        /* out_lock before a surface lock, never the other way round */
        bool got = false;
        pthread_mutex_lock(&c->out_lock);
        if (c->used && c->mpi && __atomic_load_n(&c->life, __ATOMIC_ACQUIRE) == life) {
            MppFrame f = NULL;
            while (!c->out_started && c->mpi->decode_get_frame(c->mpp, &f) == MPP_OK && f) { assign_mpp_frame(f, c, d); f = NULL; got = true; }
        }
        pthread_mutex_unlock(&c->out_lock);
        if (!got) usleep(1000);
        pthread_mutex_lock(&w->lock);
    }
    if (--w->waiters == 0 && w->dying) pthread_cond_broadcast(&w->cond);
    pthread_mutex_unlock(&w->lock);
    long long us = rk_now_us() - t0;
    if (*late) LOG("pace: surface=0x%x not decoded after %lld us: not waiting longer", (unsigned)sid, us);
    return us;
}

/* sid: the surface this picture lands on; shown: its show_frame */
static void av1_pace(RKContext *c, RKDriver *d, VAContextID cid, VASurfaceID sid, bool shown) {
    int depth = pace_depth();
    if (depth == 0) return;
    RKSurface *s = surface_by_id(d, sid);
    unsigned i = c->pace_n++ & 7;
    c->pace_sid[i] = sid; c->pace_gen[i] = 0;
    if (s) { pthread_mutex_lock(&s->lock); c->pace_gen[i] = s->gen; pthread_mutex_unlock(&s->lock); }
    int since = __atomic_add_fetch(&c->pics_since_wait, 1, __ATOMIC_RELAXED);
    if (since > (1 << 30)) __atomic_store_n(&c->pics_since_wait, PACE_AFTER + 1, __ATOMIC_RELAXED);
    if (since == PACE_AFTER + 1 && c->pace_n > PACE_AFTER)
        LOG("pace: context 0x%x: no wait on a picture for %d pictures: pacing on (%d in flight)", cid, PACE_AFTER, depth);
    if (since <= PACE_AFTER) return;
    bool late;
    /* Start window.  Waiting for the picture two back leaves a new decoder's first pictures unguarded: Chromium
       shows the first picture as soon as it has it, and after a YouTube rung switch (a new decoder) it keeps playing,
       while a new 4K decoder is slow for its first pictures (first output 44-133 ms after mpp_init: info change and
       buffer allocation; every surface is new, so every copy is a first touch; and a temporal unit can bring four
       hidden pictures before its shown one).  Measured with a start/switch frame checker (MSE 1080p -> 4K): 3 shown
       pictures guarded the start, the switch needed 12.  So the first RKVA_PACE_START (default 25) shown pictures are decoded
       now -- a held picture is forced early, the 'H' path with a capable MPP, a re-decode later without -- and
       EndPicture waits for the picture itself.  Only for a client that imports surfaces before decoding into them
       (c->importer: Chromium, GStreamer); mpv and FFmpeg export after decoding, and a client that waits on its
       pictures ends the window at its first wait. */
    int left = __atomic_load_n(&c->start_left, __ATOMIC_RELAXED);
    bool all = left >= PACE_START_ALL / 2;
    if (!c->start_t0) c->start_t0 = rk_now_us();
    /* the window ends after RKVA_PACE_START shown pictures AND RKVA_PACE_START_MS since the first picture */
    bool timed = left == 0 && c->start_shown > 0 && __atomic_load_n(&c->pics_since_wait, __ATOMIC_RELAXED) > PACE_AFTER &&
                 rk_now_us() - c->start_t0 < (long long)pace_start_ms() * 1000;
    if (left > 0 && !all && c->pace_n > 160 + 120 * (unsigned)pace_start_ms() / 1000) { __atomic_store_n(&c->start_left, 0, __ATOMIC_RELAXED); left = 0; timed = false; }
    if ((left > 0 || timed) && c->importer) {
        /* A hidden picture is not forced: shown early its header differs, so MPP cannot hold it and it would be
           decoded twice (measured: 880 extra decodes a minute at 4K, Chromium dropping half its frames).  It needs no
           forcing either: a temporal unit carries exactly one shown frame, so the shown picture that follows a hidden
           one in its unit resolves it (submitted in that EndPicture, decoded before the shown one), and a later
           show_existing_frame of it -- which Chromium displays with no VA call -- finds it decoded. */
        if (!shown) return;
        if (!all && left > 0) __atomic_store_n(&c->start_left, left - 1, __ATOMIC_RELAXED);
        av1_force_pending(c, d, c->render_target);   /* no-op for a shown KEY (already submitted) */
        /* wait until the picture is decoded: a capped wait would hand the client an undecoded picture */
        long long us = pace_wait(c, d, sid, c->pace_gen[i], PACE_CAP_SELF_MS, &late);
        if (us > 300000) LOG("pace: context 0x%x: start picture surface=0x%x took %lld us", cid, (unsigned)sid, us);
        if (late && left > 0) {                  /* MPP is not delivering: one capped wait, not up to 25 of them */
            __atomic_store_n(&c->start_left, 0, __ATOMIC_RELAXED);
            LOG("pace: context 0x%x: start window ended early, surface=0x%x hit the %d ms cap", cid, (unsigned)sid, PACE_CAP_SELF_MS);
        }
        if (!all) {
            c->start_shown++; c->start_us += us;
            if (c->start_shown <= 3) LOG("pace: context 0x%x: start picture surface=0x%x decoded in %lld us%s", cid, (unsigned)sid, us, late ? " (cap)" : "");
        } else {
            c->pace_checked++;
            if (us >= 1000) { c->pace_waited++; c->pace_us += us; if (us > c->pace_max_us) c->pace_max_us = us; }
            if (c->pace_checked >= PACE_SUMMARY) {
                LOG("pace: context 0x%x: %u of the last %u shown pictures waited for themselves, mean %lld us, max %lld us", cid,
                    c->pace_waited, c->pace_checked, c->pace_waited ? c->pace_us / c->pace_waited : 0LL, c->pace_max_us);
                c->pace_checked = c->pace_waited = 0; c->pace_us = c->pace_max_us = 0;
            }
        }
        return;
    }
    /* Past the start window, with an MPP that holds early decodes (c->av1_defer), every shown picture is decoded now
       too, without waiting for it: that costs MPP nothing extra (Firefox takes this path for every picture), and the
       newest picture is no longer held until its successor arrives -- the picture after a hidden one at a rung
       switch, or the last picture of a stream, which Chromium would otherwise show before it is decoded (KI-15).
       Without the hold it would mean a second decode of every picture, so other MPP builds keep the old way. */
    if (c->start_shown && !c->start_logged) {
        c->start_logged = true;
        LOG("pace: context 0x%x: start window done: %u shown pictures in %lld ms, %lld us in EndPicture", cid,
            c->start_shown, (rk_now_us() - c->start_t0) / 1000, c->start_us);
    }
    if (shown && c->av1_defer && c->importer) av1_force_pending(c, d, c->render_target);
    if (c->pace_n <= (unsigned)depth) return;
    unsigned j = (c->pace_n - 1 - (unsigned)depth) & 7;
    long cap_ms = (c->pace_n - 1 - (unsigned)depth) < 4 ? PACE_CAP_START_MS : PACE_CAP_MS;
    long long us = pace_wait(c, d, c->pace_sid[j], c->pace_gen[j], cap_ms, &late);
    c->pace_checked++;
    if (us >= 1000) { c->pace_waited++; c->pace_us += us; if (us > c->pace_max_us) c->pace_max_us = us; }
    if (c->pace_checked >= PACE_SUMMARY) {
        LOG("pace: context 0x%x: %u of the last %u pictures waited, mean %lld us, max %lld us%s", cid, c->pace_waited,
            c->pace_checked, c->pace_waited ? c->pace_us / c->pace_waited : 0LL, c->pace_max_us, c->out_started ? "" : " (poll mode)");
        c->pace_checked = c->pace_waited = 0; c->pace_us = c->pace_max_us = 0;
    }
}

/* The bit depth of the picture the client just handed over, as far as its own parameters say: 1 = 10-bit, 0 = 8-bit,
   -1 = not told here (AV1 looks at its picture parameters itself, in do_av1_decode_locked). */
static int picture_is_10bit(const RKContext *c) {
    switch (c->coding) {
    case MPP_VIDEO_CodingAVC:  return c->last_pp.bit_depth_luma_minus8 > 0;
    case MPP_VIDEO_CodingHEVC: return c->last_pp_hevc.bit_depth_luma_minus8 > 0;
    case MPP_VIDEO_CodingVP9:  return c->profile == VAProfileVP9Profile2;
    case MPP_VIDEO_CodingVP8:  return 0;
    default:                   return -1;
    }
}

static VAStatus rk_EndPicture(VADriverContextP ctx, VAContextID ctx_id) {
    LOG("EndPicture: ctx=0x%x", ctx_id);
    RKDriver  *d = drv_from_ctx(ctx);
    RKVpp     *v = vpp_by_id(d, ctx_id);
    if (v) return vpp_end(v, ctx_id);
    RKContext *c = context_by_id(d, ctx_id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;

    /* An imported surface is the client's buffer of one bit depth; a picture of the other depth cannot be written
       into it (rk_copy_into_surface).  Where the client's own parameters name the depth, say so now, before MPP
       decodes anything: a client that never syncs its pictures (Chromium) learns of it only from this call.  The
       copy keeps its own guard for a stream that turns out other than announced. */
    if (c->coding != MPP_VIDEO_CodingAV1) {
        RKSurface *rt = surface_by_id(d, c->render_target);
        int ten = (rt && rt->imported) ? picture_is_10bit(c) : -1;
        if (ten >= 0 && (ten != 0) != rt->rt_10bit) {
            LOG("EndPicture: %d-bit picture for imported surface 0x%x, which is %s: refused", ten ? 10 : 8,
                (unsigned)c->render_target, rt->rt_10bit ? "P010" : "NV12");
            pthread_mutex_lock(&rt->lock);       /* nothing will come out of MPP for it: release whoever waits */
            rt->decoded = true; rt->decode_failed = true;
            pthread_cond_broadcast(&rt->cond);
            pthread_mutex_unlock(&rt->lock);
            c->h264_expect_second_field = false;
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
    }

    VAStatus st;
    long long t_ep0 = rk_now_us();
    if (c->coding == MPP_VIDEO_CodingAVC)
        st = do_h264_decode(c, d);
    else if (c->coding == MPP_VIDEO_CodingAV1) {
        st = do_av1_decode(c, d);
        if (st == VA_STATUS_SUCCESS) {
            pthread_mutex_lock(&c->av1_lock);
            bool mine = c->av1_pending.surface == c->render_target;
            VASurfaceID os = mine ? c->av1_pending.out_surface : c->render_target;
            bool shown = mine && c->av1_pending.pp.pic_info_fields.bits.show_frame;
            pthread_mutex_unlock(&c->av1_lock);
            if (shown) zc_track(d, c, os);       /* zero-copy evidence: the client shows no hidden picture this way */
            av1_pace(c, d, ctx_id, os, shown);
        }
    } else
        st = do_generic_decode(c, d);
    LOG("EndPicture: done in %lld us", rk_now_us() - t_ep0);

    return st;
}

/* Wait until the surface's picture is decoded (vaSyncSurface without the zero-copy settle: ExportSurfaceHandle
   uses this, since its own export makes the copy unnecessary). */
static VAStatus rk_sync_wait_decoded(VADriverContextP ctx, VASurfaceID id);
static VAStatus rk_sync_wait(VADriverContextP ctx, VASurfaceID id) {
    VAStatus st = rk_sync_wait_decoded(ctx, id);
    if (st != VA_STATUS_SUCCESS) return st;
    /* The wait is over, but the picture may not be in the surface: it could not be put there (decode_failed).  The
       client would otherwise show whatever its buffer held before, on the word of a successful sync. */
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);         /* looked up again, as rk_SyncSurface does after the wait */
    if (!s) return st;
    pthread_mutex_lock(&s->lock);
    bool failed = s->decode_failed;
    pthread_mutex_unlock(&s->lock);
    if (failed) {
        LOG("SyncSurface: surface=0x%x holds no picture (it could not be written into this surface): decoding error", id);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    return st;
}

static VAStatus rk_sync_wait_decoded(VADriverContextP ctx, VASurfaceID id) {
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;

    pthread_mutex_lock(&s->lock);
    bool ready  = s->decoded || (s->ctx_id == 0);  /* not started = placeholder valid */
    VAContextID cid = s->ctx_id;
    pthread_mutex_unlock(&s->lock);
    if (cid) pace_note_wait(d, cid);

    if (ready) {
        LOG("SyncSurface: surface=0x%x prime_fd=%d ready", id, s->prime_fd);
        return VA_STATUS_SUCCESS;
    }

    /* EndPicture already polled 500ms; if the surface still isn't decoded
     * (B-frame pipeline priming, slow keyframe), actively drain MPP here
     * instead of sleeping on a cond that will never be signalled. */
    RKContext *c = context_by_id(d, cid);
    if (c && c->coding == MPP_VIDEO_CodingAV1)
        av1_force_pending(c, d, id);
    if (!c) {                                  /* destroyed before we got here: nothing will decode it */
        pthread_mutex_lock(&s->lock);
        bool ok = s->decoded;
        pthread_mutex_unlock(&s->lock);
        LOG("SyncSurface: surface=0x%x context 0x%x no longer exists", id, cid);
        return ok ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
    }
    struct timespec deadline;                 /* monotonic: a wall-clock step must neither stretch nor cut the wait */
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 3;

    LOG("SyncSurface: surface=0x%x draining MPP ctx=0x%x", id, cid);
    long long t_sync0 = rk_now_us(); int n_frames = 0, n_sleeps = 0, n_waits = 0;
    unsigned life = __atomic_load_n(&c->life, __ATOMIC_ACQUIRE);
    if (c->out_started) {
        /* the output thread routes frames and broadcasts s->cond; DestroyContext broadcasts too after clearing the
           slot (life changes).  The 50 ms slices are only a safety net. */
        bool gone = false, dying = false;
        pthread_mutex_lock(&s->lock);
        bool reg = !s->dying;
        if (reg) s->waiters++; else dying = true;
        while (reg && !s->decoded) {
            if (s->dying) { dying = true; break; }
            if (life == 0 || __atomic_load_n(&c->life, __ATOMIC_ACQUIRE) != life) { gone = true; break; }
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > deadline.tv_sec || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) break;
            struct timespec slice = now;
            slice.tv_nsec += 50 * 1000000L; if (slice.tv_nsec >= 1000000000L) { slice.tv_sec++; slice.tv_nsec -= 1000000000L; }
            if (slice.tv_sec > deadline.tv_sec || (slice.tv_sec == deadline.tv_sec && slice.tv_nsec > deadline.tv_nsec)) slice = deadline;
            pthread_cond_clockwait(&s->cond, &s->lock, CLOCK_MONOTONIC, &slice);
            n_waits++;
        }
        bool done = s->decoded;
        int pfd = s->prime_fd;
        if (reg && --s->waiters == 0 && s->dying) pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);          /* s may be destroyed from here on if it is dying: no more access */
        if (done) LOG("SyncSurface: surface=0x%x OK prime_fd=%d waited_us=%lld frames=%d sleeps=%d waits=%d", id, pfd, rk_now_us() - t_sync0, n_frames, n_sleeps, n_waits);
        else if (dying) LOG("SyncSurface: surface=0x%x destroyed while waiting", id);
        else if (gone) LOG("SyncSurface: surface=0x%x context 0x%x destroyed while waiting", id, cid);
        else LOG("SyncSurface: TIMEOUT surface=0x%x prime_fd=%d", id, pfd);
        return done ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
    }
    pthread_mutex_lock(&s->lock);
    bool preg = !s->dying, pdone = s->decoded;
    if (preg) s->waiters++;
    pthread_mutex_unlock(&s->lock);
    if (!preg) {                                 /* being destroyed: s is not ours to touch any more */
        LOG("SyncSurface: surface=0x%x destroyed while waiting", id);
        return pdone ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
    }
    for (;;) {
        pthread_mutex_lock(&s->lock);
        bool done = s->decoded, dying = s->dying;
        int pfd = s->prime_fd;
        pthread_mutex_unlock(&s->lock);
        if (done) { LOG("SyncSurface: surface=0x%x OK prime_fd=%d waited_us=%lld frames=%d sleeps=%d waits=%d", id, pfd, rk_now_us() - t_sync0, n_frames, n_sleeps, n_waits); break; }
        if (dying) { LOG("SyncSurface: surface=0x%x destroyed while waiting", id); break; }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            LOG("SyncSurface: TIMEOUT surface=0x%x prime_fd=%d", id, pfd);
            break;
        }

        if (c) {
            MppFrame frame = NULL;
            pthread_mutex_lock(&c->out_lock);
            /* destroyed meanwhile: nothing left to drain, and a decoder created in the slot since is not ours */
            if (!c->used || !c->mpi || life == 0 || __atomic_load_n(&c->life, __ATOMIC_ACQUIRE) != life) {
                pthread_mutex_unlock(&c->out_lock);
                LOG("SyncSurface: surface=0x%x context 0x%x destroyed while waiting", id, cid);
                break;
            }
            /* an output thread started since drains MPP itself */
            bool got = (!c->out_started && c->mpi->decode_get_frame(c->mpp, &frame) == MPP_OK && frame);
            if (got) assign_mpp_frame(frame, c, d);
            pthread_mutex_unlock(&c->out_lock);
            if (got) { n_frames++; continue; } /* recheck immediately without sleeping */
        }
        n_sleeps++;
        usleep(1000);
    }
    pthread_mutex_lock(&s->lock);
    bool final_ok = s->decoded;
    if (--s->waiters == 0 && s->dying) pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);              /* s may be destroyed from here on if it is dying */
    return final_ok ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
}

static VAStatus rk_SyncSurface(VADriverContextP ctx, VASurfaceID id) {
    VAStatus st = rk_sync_wait(ctx, id);
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);
    if (st == VA_STATUS_SUCCESS && s) {
        /* zero-copy: synced but not exported since this decode -- the client reads the surface through an older
           import of priv_buf (Chromium) or will map it: give priv_buf the picture */
        pthread_mutex_lock(&s->lock);
        zc_evidence_locked(d, s, id, ZC_EV_SYNC);   /* zero-copy evidence: the client waited for this picture itself */
        bool need = s->zc_frame && !s->zc_exported;
        pthread_mutex_unlock(&s->lock);
        /* keep_exported: an ExportSurfaceHandle on another thread may hand MPP's buffer out between the check
           above and the copy; materialize re-checks under the lock and then keeps the frame */
        if (need) surface_zc_materialize(d, s, true);
    }
    return st;
}

static VAStatus rk_SyncSurface2(VADriverContextP ctx,
                                  VASurfaceID id, uint64_t timeout_ns) {
    (void)timeout_ns;
    return rk_SyncSurface(ctx, id);
}

/* ── video processing (VAProfileNone / VAEntrypointVideoProc) ────────
 * A second kind of context beside the decoders.  It writes a rectangle of one surface, scaled, into a rectangle of
 * another, on the CPU (vpp.c).  It is here for Chromium 160 and newer, which clears every surface it allocates or
 * imports for a decoder with such a blit from a 16x16 surface of zeros (VaapiVideoDecoder::ClearVASurfaceWithVpp),
 * and which gives up hardware decoding at the first surface ("Failed to clear VASurface with VPP") when the driver
 * has no video processing entrypoint.
 *
 * What it is:
 *  - NV12 and P010 in and out, in any pairing; nearest-neighbour scaling.  No colour conversion, no filters, no
 *    rotation, mirroring or blending: a pipeline that asks for one is refused, never run without it (vpp_blit), and
 *    the capability queries (vtable_vpp) say the same.
 *  - A context is a slot in RKDriver.vpp, not an RKContext: no MPP decoder, no threads, and none of the 8 decoder
 *    slots.
 *  - The blit runs inside vaRenderPicture, one per pipeline buffer, and is finished when that call returns.
 *    vaEndPicture has nothing left to do and vaSyncSurface on the target nothing to wait for.
 *  - The target's decode state does not change: gen, ctx_id, decoded and pre_exported stay as they were.  A surface
 *    Chromium exported and then cleared is still "exported before its first decode" when the decoder gets it (the
 *    importer rule, rk_BeginPicture), and vaSyncSurface on it returns at once.
 *  - A decode still in flight on either surface is waited for first, as vaSyncSurface would, and a frame MPP still
 *    holds for either one (zero-copy) is copied into the surface's own buffer, which is what a blit reads and writes.
 *  - A target whose buffer the client holds (imported, or exported before decoding) may still be read by the GPU.
 *    The write waits for those readers, at most VPP_READER_MS, and then goes ahead: Chromium holds its VA lock across
 *    the call, and a reader can never be waiting on this thread (write fences are signalled by the decoders' output
 *    threads).  The decode copy's START ioctl is left out as it is in fence mode: it would wait without a bound, and
 *    for a CPU writer it does nothing else on arm64.
 *  - Each buffer is held by reference for the blit, read under its surface's lock; no two surface locks are ever
 *    held together and none is held while pixels move.
 *  - Offered to Chromium only, unless RKVA_VPP says otherwise (vpp_offered above).
 */
#define VPP_READER_MS 100     /* longest wait for the GPU users of a buffer the client holds, before a blit touches it */

static VAStatus vpp_create(RKDriver *d, VAContextID *out_id) {
    pthread_mutex_lock(&d->obj_lock);
    for (unsigned i = 0; i < MAX_VPP; i++) {
        if (d->vpp[i].used) continue;
        d->vpp[i].used   = true;
        d->vpp[i].target = VA_INVALID_SURFACE;
        d->vpp[i].layers = 0;
        pthread_mutex_unlock(&d->obj_lock);
        *out_id = VPP_ID_BASE + i;
        LOG("CreateContext: video processing context 0x%x", (unsigned)*out_id);
        return VA_STATUS_SUCCESS;
    }
    pthread_mutex_unlock(&d->obj_lock);
    LOG("CreateContext: all %d video processing contexts in use", MAX_VPP);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus vpp_destroy(RKDriver *d, VAContextID id) {
    pthread_mutex_lock(&d->obj_lock);
    RKVpp *v = vpp_by_id(d, id);
    if (v) v->used = false;
    pthread_mutex_unlock(&d->obj_lock);
    return v ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONTEXT;
}

static VAStatus vpp_begin(RKDriver *d, RKVpp *v, VAContextID id, VASurfaceID target) {
    if (!surface_by_id(d, target)) {
        LOG("BeginPicture: vpp ctx=0x%x: no surface 0x%x", (unsigned)id, (unsigned)target);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    v->target = target;
    v->layers = 0;
    return VA_STATUS_SUCCESS;
}

/* Does the pipeline ask for a colour conversion?  Both sides name a standard, or a range, and they differ.  A side
   left at None (Chromium leaves both) asks for nothing. */
static bool vpp_converts_colour(const VAProcPipelineParameterBuffer *p) {
    const VAProcColorProperties *in = &p->input_color_properties, *out = &p->output_color_properties;
    VAProcColorStandardType a = p->surface_color_standard, b = p->output_color_standard;
    if (in->color_range != VA_SOURCE_RANGE_UNKNOWN && out->color_range != VA_SOURCE_RANGE_UNKNOWN &&
        in->color_range != out->color_range)
        return true;
    if (a == VAProcColorStandardNone || b == VAProcColorStandardNone) return false;
    if (a != b) return true;
    return a == VAProcColorStandardExplicit &&
           (in->colour_primaries != out->colour_primaries || in->transfer_characteristics != out->transfer_characteristics ||
            in->matrix_coefficients != out->matrix_coefficients);
}

/* The matrix the background colour is converted with: the one the output names, BT.709 if it names another, and
   by size if it names none (SD is BT.601). */
static bool vpp_background_bt601(const VAProcPipelineParameterBuffer *p, int height) {
    unsigned mc = p->output_color_properties.matrix_coefficients;     /* H.273: 1 = BT.709, 5 and 6 = BT.601 */
    switch (p->output_color_standard) {
    case VAProcColorStandardBT601:
    case VAProcColorStandardBT470BG:
    case VAProcColorStandardSMPTE170M: return true;
    case VAProcColorStandardNone:      return height <= 576;
    case VAProcColorStandardExplicit:  return mc == 5 || mc == 6 || ((mc == 0 || mc == 2) && height <= 576);
    default:                           return false;
    }
}

/* Before a blit touches a surface: a picture still being decoded into it comes first, and a frame MPP still holds
   for it goes into the surface's own buffer.  keep_exported as for surface_zc_materialize: the source keeps a frame
   the client was handed, the target gives it up (the client renders into the surface again). */
static VAStatus vpp_settle(VADriverContextP ctx, VASurfaceID id, bool keep_exported) {
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&s->lock);
    bool busy = !s->decoded && s->ctx_id != 0;
    pthread_mutex_unlock(&s->lock);
    VAStatus st = VA_STATUS_SUCCESS;
    if (busy) {
        st = rk_sync_wait(ctx, id);
        s = surface_by_id(d, id);                /* the wait may have outlived the surface */
        if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    surface_zc_materialize(d, s, keep_exported); /* does nothing unless a frame is held */
    return st;
}

/* What a blit needs of one surface: its buffer, held by reference, and the picture's layout in it. */
typedef struct {
    MppBuffer  buf;
    RkVppImage im;
    int        fd;         /* the buffer's fd (MPP's, valid while buf is held) */
    bool       imported;   /* the client's own dma-buf */
    bool       held;       /* the client holds the buffer and may use it outside VA: imported, or exported before decoding */
} VppSurf;

/* Read the surface under its lock and take a reference on its buffer (dropped by the caller with mpp_buffer_put).
   source: a surface whose picture could not be decoded has nothing to read. */
static VAStatus vpp_surf_get(RKSurface *s, bool source, VppSurf *o) {
    memset(o, 0, sizeof *o);
    o->fd = -1;
    pthread_mutex_lock(&s->lock);
    VAStatus st = (s->dying || !s->priv_buf) ? VA_STATUS_ERROR_INVALID_SURFACE
                : (source && s->decode_failed) ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
    bool   ten = surf_is_10bit(s);
    int    hs = s->hstride ? s->hstride : s->width, vs = s->vstride ? s->vstride : s->height;
    int    w = s->width, h = s->height, irows = s->imp_rows;
    size_t isize = s->imp_size;
    if (st == VA_STATUS_SUCCESS) {
        o->buf = s->priv_buf;
        mpp_buffer_inc_ref(o->buf);
        o->imported = s->imported;
        o->held     = s->imported || s->pre_exported;
    }
    pthread_mutex_unlock(&s->lock);
    if (st != VA_STATUS_SUCCESS) return st;
    /* the layout every reader and writer of priv_buf uses: both planes at one pitch, chroma after vstride rows */
    size_t   bps = ten ? 2 : 1, pitch = (size_t)(hs > 0 ? hs : 0) * bps, uv = pitch * (size_t)(vs > 0 ? vs : 0);
    size_t   size = o->imported ? isize : mpp_buffer_get_size(o->buf);
    uint8_t *base = (uint8_t *)mpp_buffer_get_ptr(o->buf);
    if (!base || !pitch || w <= 0 || h <= 0 || size <= uv) {
        mpp_buffer_put(o->buf);
        o->buf = NULL;
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    o->fd = mpp_buffer_get_fd(o->buf);
    o->im = (RkVppImage){ .base = base, .pitch = pitch, .uv_offset = uv, .ten = ten, .width = w, .height = h,
                          .rows = (o->imported && irows < vs) ? irows : vs,   /* a client's buffer may end early */
                          .uv_rows = (int)((size - uv) / pitch) };
    return VA_STATUS_SUCCESS;
}

/* CPU reads of a client's own buffer (an imported surface as the source): wait, with a bound, for whoever still
   writes it, then tell the exporter -- a device may have written it, and the CPU must not read its cached copy.
   false = still being written after the bound: the read goes ahead without the ioctl, which would wait unbounded. */
static bool vpp_read_begin(int fd) {
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    if (!(poll(&pf, 1, VPP_READER_MS) > 0 && (pf.revents & POLLIN))) return false;
    struct dma_buf_sync s = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    return true;
}
static void vpp_read_end(int fd) {
    struct dma_buf_sync s = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

/* One pipeline buffer: p->surface, or a region of it, into the context's target. */
static VAStatus vpp_blit(VADriverContextP ctx, RKVpp *v, VAContextID id, const VAProcPipelineParameterBuffer *p) {
    RKDriver   *d = drv_from_ctx(ctx);
    VASurfaceID sid = p->surface, tid = v->target;
    /* What this path does not do is refused: a blit that left a filter or a conversion out without a word would hand
       the client a picture it did not ask for. */
    if (p->num_filters) {
        LOG("vpp: ctx=0x%x: %u filter(s) asked for and none exist here: refused", (unsigned)id, p->num_filters);
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    }
    if (p->rotation_state != VA_ROTATION_NONE || p->mirror_state != VA_MIRROR_NONE || p->blend_state || p->num_additional_outputs) {
        LOG("vpp: ctx=0x%x: rotation %u, mirror %u, blending %s, %u additional outputs: not implemented, refused",
            (unsigned)id, p->rotation_state, p->mirror_state, p->blend_state ? "yes" : "no", p->num_additional_outputs);
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (vpp_converts_colour(p)) {
        LOG("vpp: ctx=0x%x: colour standard %d -> %d, range %u -> %u: colour conversion is not implemented, refused",
            (unsigned)id, (int)p->surface_color_standard, (int)p->output_color_standard,
            p->input_color_properties.color_range, p->output_color_properties.color_range);
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (sid == tid) {
        LOG("vpp: ctx=0x%x: surface 0x%x is both source and target: refused", (unsigned)id, (unsigned)sid);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    long long t0 = rk_now_us();
    VAStatus st = vpp_settle(ctx, sid, true);
    if (st == VA_STATUS_SUCCESS && vpp_settle(ctx, tid, false) == VA_STATUS_ERROR_INVALID_SURFACE)
        st = VA_STATUS_ERROR_INVALID_SURFACE;    /* a target whose own decode failed can still be written */
    RKSurface *src = surface_by_id(d, sid), *dst = surface_by_id(d, tid);
    if (st == VA_STATUS_SUCCESS && (!src || !dst)) st = VA_STATUS_ERROR_INVALID_SURFACE;
    VppSurf S = { 0 }, D = { 0 };
    if (st == VA_STATUS_SUCCESS) st = vpp_surf_get(src, true, &S);
    if (st == VA_STATUS_SUCCESS) st = vpp_surf_get(dst, false, &D);
    if (st != VA_STATUS_SUCCESS) {
        if (S.buf) mpp_buffer_put(S.buf);
        LOG("vpp: ctx=0x%x: surface 0x%x -> 0x%x: %s (status 0x%x)", (unsigned)id, (unsigned)sid, (unsigned)tid,
            st == VA_STATUS_ERROR_DECODING_ERROR ? "the source holds no decoded picture" : "a surface is missing or unusable", (unsigned)st);
        return st;
    }

    /* NULL = the whole picture, on either side */
    RkVppRect sr = { 0, 0, S.im.width, S.im.height }, dr = { 0, 0, D.im.width, D.im.height };
    if (p->surface_region) { VARectangle r = *p->surface_region; sr = (RkVppRect){ r.x, r.y, r.width, r.height }; }
    if (p->output_region)  { VARectangle r = *p->output_region;  dr = (RkVppRect){ r.x, r.y, r.width, r.height }; }
    if (!rk_vpp_rect_ok(&S.im, sr) || !rk_vpp_rect_ok(&D.im, dr)) {
        LOG("vpp: ctx=0x%x: region %d,%d %dx%d of surface 0x%x (%dx%d) -> region %d,%d %dx%d of surface 0x%x (%dx%d): empty or outside the picture, refused",
            (unsigned)id, sr.x, sr.y, sr.w, sr.h, (unsigned)sid, S.im.width, S.im.height,
            dr.x, dr.y, dr.w, dr.h, (unsigned)tid, D.im.width, D.im.height);
        st = VA_STATUS_ERROR_INVALID_PARAMETER;
    } else {
        bool synced = S.imported && S.fd >= 0 && vpp_read_begin(S.fd);
        /* the target's GPU readers (see the notes above): bounded, and the write goes ahead either way */
        bool busy = D.held && D.fd >= 0 && !dmabuf_idle_wait(D.fd, VPP_READER_MS);
        /* Outside the output region: the background colour, for the first blit of a picture only (a later one adds
           to what is there), and only if the colour is not transparent. */
        bool whole = dr.x == 0 && dr.y == 0 && dr.w == D.im.width && dr.h == D.im.height;
        bool fill  = v->layers == 0 && !whole && (p->output_background_color >> 24) != 0;
        if (fill) {
            uint8_t y, cb, cr;
            rk_vpp_argb_to_yuv(p->output_background_color, vpp_background_bt601(p, D.im.height), &y, &cb, &cr);
            rk_vpp_fill_outside(&D.im, dr, y, cb, cr);
        }
        if (!rk_vpp_blit(&S.im, sr, &D.im, dr)) st = VA_STATUS_ERROR_ALLOCATION_FAILED;
        if (D.imported) import_cpu_access(D.fd, false);      /* the client's dma-buf: CPU writes done (no wait) */
        if (synced) vpp_read_end(S.fd);
        LOG("vpp: ctx=0x%x surface=0x%x %s %d,%d %dx%d -> surface=0x%x %s %d,%d %dx%d%s us=%lld%s%s",
            (unsigned)id, (unsigned)sid, S.im.ten ? "P010" : "NV12", sr.x, sr.y, sr.w, sr.h,
            (unsigned)tid, D.im.ten ? "P010" : "NV12", dr.x, dr.y, dr.w, dr.h, fill ? " +background" : "",
            rk_now_us() - t0, busy ? " (target still read by the GPU after the wait: written anyway)" : "",
            st != VA_STATUS_SUCCESS ? " FAILED: out of memory" : "");
    }
    mpp_buffer_put(S.buf);
    mpp_buffer_put(D.buf);
    return st;
}

/* vaRenderPicture on a video processing context: every buffer is a pipeline, run at once and in order. */
static VAStatus vpp_render(VADriverContextP ctx, RKVpp *v, VAContextID id, VABufferID *buffers, int n) {
    RKDriver *d = drv_from_ctx(ctx);
    if (v->target == VA_INVALID_SURFACE) {
        LOG("RenderPicture: vpp ctx=0x%x outside vaBeginPicture/vaEndPicture", (unsigned)id);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    for (int i = 0; i < n; i++) {
        RKBuffer *b = buffer_by_id(d, buffers[i]);
        if (!b || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;
        if (b->type != VAProcPipelineParameterBufferType) {
            LOG("RenderPicture: vpp ctx=0x%x: buffer type %d is not a pipeline parameter buffer: refused", (unsigned)id, (int)b->type);
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        }
        /* a copy: the client may rewrite its buffer, and a shorter one (an older struct) reads as zeros beyond its end */
        VAProcPipelineParameterBuffer p;
        size_t have = (size_t)b->size * b->num_elements;
        memset(&p, 0, sizeof p);
        memcpy(&p, b->data, have < sizeof p ? have : sizeof p);
        VAStatus st = vpp_blit(ctx, v, id, &p);
        if (st != VA_STATUS_SUCCESS) return st;
        v->layers++;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus vpp_end(RKVpp *v, VAContextID id) {
    if (v->target == VA_INVALID_SURFACE) {
        LOG("EndPicture: vpp ctx=0x%x without vaBeginPicture", (unsigned)id);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    LOG("EndPicture: vpp ctx=0x%x surface=0x%x: %u blit(s), done", (unsigned)id, (unsigned)v->target, v->layers);
    v->target = VA_INVALID_SURFACE;
    v->layers = 0;
    return VA_STATUS_SUCCESS;
}

/* The capability queries (libva's vtable_vpp; installed only where the entrypoint is offered).  Chromium asks none
   of them; GStreamer's va plugin and FFmpeg's VPP filters ask all three before they use a context. */
static VAStatus rk_QueryVideoProcFilters(VADriverContextP ctx, VAContextID context,
                                         VAProcFilterType *filters, unsigned int *num_filters) {
    (void)filters;
    if (!vpp_by_id(drv_from_ctx(ctx), context)) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!num_filters) return VA_STATUS_ERROR_INVALID_PARAMETER;
    *num_filters = 0;                            /* no deinterlacing, denoising, sharpening or colour balance */
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_QueryVideoProcFilterCaps(VADriverContextP ctx, VAContextID context, VAProcFilterType type,
                                            void *filter_caps, unsigned int *num_filter_caps) {
    (void)filter_caps;
    if (!vpp_by_id(drv_from_ctx(ctx), context)) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (num_filter_caps) *num_filter_caps = 0;
    LOG("QueryVideoProcFilterCaps: filter type %d: there are no filters", (int)type);
    return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
}

static VAStatus rk_QueryVideoProcPipelineCaps(VADriverContextP ctx, VAContextID context, VABufferID *filters,
                                              unsigned int num_filters, VAProcPipelineCaps *caps) {
    (void)filters;
    if (!vpp_by_id(drv_from_ctx(ctx), context)) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!caps) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (num_filters) return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    /* The colour standards are labels a pipeline may carry on both sides: samples are copied as they are, and a
       pipeline that names two different ones is refused (vpp_converts_colour). */
    static VAProcColorStandardType standards[] = { VAProcColorStandardBT601, VAProcColorStandardBT709, VAProcColorStandardBT2020 };
    static uint32_t formats[] = { VA_FOURCC_NV12, VA_FOURCC_P010 };
    uint32_t nfmt = hide_10bit() ? 1 : 2;        /* RKVA_HIDE_10BIT: no P010, as in the surface attributes */
    memset(caps, 0, sizeof *caps);               /* no references, no blending, no mirroring, no additional outputs */
    caps->input_color_standards      = standards;
    caps->num_input_color_standards  = sizeof standards / sizeof standards[0];
    caps->output_color_standards     = standards;
    caps->num_output_color_standards = sizeof standards / sizeof standards[0];
    caps->rotation_flags             = 1u << VA_ROTATION_NONE;
    caps->input_pixel_format         = formats;
    caps->num_input_pixel_formats    = nfmt;
    caps->output_pixel_format        = formats;
    caps->num_output_pixel_formats   = nfmt;
    caps->max_input_width  = caps->max_output_width  = 7680;   /* the surface limits (rk_QuerySurfaceAttrs) */
    caps->max_input_height = caps->max_output_height = 4320;
    caps->min_input_width  = caps->min_output_width  = 16;
    caps->min_input_height = caps->min_output_height = 16;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_QuerySurfaceStatus(VADriverContextP ctx,
                                       VASurfaceID id,
                                       VASurfaceStatus *status) {
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&s->lock);
    *status = s->decoded ? VASurfaceReady : VASurfaceRendering;
    pthread_mutex_unlock(&s->lock);
    LOG("QuerySurfaceStatus: surface=0x%x status=%s", id,
        (*status == VASurfaceReady) ? "Ready" : "Rendering");
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_ExportSurfaceHandle(VADriverContextP ctx,
                                        VASurfaceID id,
                                        uint32_t mem_type,
                                        uint32_t flags,
                                        void *descriptor) {
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, id);
    LOG("ExportSurfaceHandle: surface=0x%x mem_type=0x%x flags=0x%x",
        id, mem_type, flags);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;

    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        LOG("ExportSurfaceHandle: unsupported mem_type 0x%x", mem_type);
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }

    pthread_mutex_lock(&s->lock);
    if (s->gen == 0) s->pre_exported = true;   /* nothing decoded into it yet: an import ahead of decoding */
    pthread_mutex_unlock(&s->lock);

    /* If decode is in progress, sync now so the exported DMA-BUF contains the
     * correct frame. Firefox calls ExportSurfaceHandle before SyncSurface when
     * EndPicture is async; without this the EGLImage gets stale data. */
    pthread_mutex_lock(&s->lock);
    bool needs_sync = !s->decoded && (s->ctx_id != 0);
    VAContextID pcid = s->ctx_id;
    pthread_mutex_unlock(&s->lock);
    if (needs_sync) {
        rk_sync_wait(ctx, id);
        s = surface_by_id(d, id);    /* the wait may have outlived the surface */
        if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    } else if (pcid)
        pace_note_wait(d, pcid);     /* a re-export after decoding is a wait too: the client takes the picture now */
    /* A writable export never gets MPP's buffer: that frame may be one of MPP's reference pictures.  Copy it into the
       surface's own buffer and export that (a read-only export handed out earlier keeps the frame alive). */
    if (flags & VA_EXPORT_SURFACE_WRITE_ONLY)
        surface_zc_materialize(d, s, true);

    pthread_mutex_lock(&s->lock);
    bool zc      = (s->zc_frame != NULL) && !(flags & VA_EXPORT_SURFACE_WRITE_ONLY);
    int fd       = zc ? s->zc_fd : s->prime_fd;
    int hs       = zc ? s->zc_hs : (s->hstride ? s->hstride : s->width);
    int vs       = zc ? s->zc_vs : (s->vstride ? s->vstride : s->height);
    size_t zsize = s->zc_size;
    bool decoded = s->decoded;
    bool is_placeholder = !zc && (s->priv_buf != NULL);
    bool is_10bit = surf_is_10bit(s);
    /* an imported surface hands back the client's own buffer, described as the client described it: its real size */
    uint32_t isz = !s->imported ? 0u : s->imp_size > 0xffffffffu ? 0xffffffffu : (uint32_t)s->imp_size;
    int export_fd = fd >= 0 ? dup(fd) : -1;   /* under the lock: the held frame cannot be released meanwhile */
    if (zc && export_fd >= 0) s->zc_exported = true;
    /* zero-copy evidence: the client asked for this picture's handle.  The wait above is this function's own and
       no evidence: only the client's vaSyncSurface is (rk_SyncSurface). */
    if (export_fd >= 0) zc_evidence_locked(d, s, id, ZC_EV_EXPORT);
    pthread_mutex_unlock(&s->lock);

    if (fd < 0) {
        LOG("ExportSurfaceHandle: prime_fd not ready (fd<0 decoded=%d), ERROR_INVALID_SURFACE", decoded);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    if (export_fd < 0) {
        LOG("ExportSurfaceHandle: dup(%d) failed errno=%d, ERROR_ALLOCATION_FAILED", fd, errno);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    LOG("ExportSurfaceHandle: surface=0x%x %dx%d stride=%dx%d export_fd=%d decoded=%d placeholder=%d 10bit=%d rt10=%d%s",
        id, s->width, s->height, hs, vs, export_fd, decoded, is_placeholder, is_10bit, s->rt_10bit, zc ? " zero-copy" : "");
    if (decoded) __atomic_store_n(&d->exports_decoded, true, __ATOMIC_RELEASE);   /* an exporting client: mpv, Firefox (see surface_grow); probe surfaces are undecoded */

    VADRMPRIMESurfaceDescriptor *desc = descriptor;
    memset(desc, 0, sizeof(*desc));
    desc->width       = (uint32_t)s->width;
    desc->height      = (uint32_t)s->height;
    desc->num_objects = 1;
    desc->objects[0].fd                  = export_fd;
    desc->objects[0].drm_format_modifier = 0; /* DRM_FORMAT_MOD_LINEAR */

    bool composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0;

    /* COMPOSED_LAYERS: single NV12/P010 layer with 2 planes (mpv, GStreamer).
     * SEPARATE_LAYERS (default): R8/GR88 split planes (Firefox DMABufSurfaceYUV). */
    if (!is_10bit && composed) {
        desc->fourcc     = VA_FOURCC_NV12;
        desc->num_layers = 1;
        desc->objects[0].size           = zc ? (uint32_t)zsize : isz ? isz : (uint32_t)(hs * vs * 3 / 2);
        desc->layers[0].drm_format      = RK_DRM_FORMAT_NV12;
        desc->layers[0].num_planes      = 2;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0]       = 0;
        desc->layers[0].pitch[0]        = (uint32_t)hs;
        desc->layers[0].object_index[1] = 0;
        desc->layers[0].offset[1]       = (uint32_t)(hs * vs);
        desc->layers[0].pitch[1]        = (uint32_t)hs;
        return VA_STATUS_SUCCESS;
    }
    if (is_10bit && composed) {
        desc->fourcc     = VA_FOURCC_P010;
        desc->num_layers = 1;
        desc->objects[0].size           = isz ? isz : (uint32_t)(hs * vs * 3);
        desc->layers[0].drm_format      = RK_DRM_FORMAT_P010;
        desc->layers[0].num_planes      = 2;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0]       = 0;
        desc->layers[0].pitch[0]        = (uint32_t)(hs * 2);
        desc->layers[0].object_index[1] = 0;
        desc->layers[0].offset[1]       = (uint32_t)(hs * vs * 2);
        desc->layers[0].pitch[1]        = (uint32_t)(hs * 2);
        return VA_STATUS_SUCCESS;
    }

    desc->num_layers = 2;

    if (is_10bit) {
        /*
         * P010: 10-bit NV12 semi-planar.  Each luma/chroma sample is uint16.
         * Two-layer layout matching Firefox DMABufSurfaceYUV P010 import:
         *   layer 0 → DRM_FORMAT_R16    (Y,  16-bit luma, 10 significant bits)
         *   layer 1 → DRM_FORMAT_GR1616 (UV, 2×16-bit interleaved chroma)
         * Both layers share pitch = hs*2 (bytes per luma row).
         * UV offset = hs*vs*2 (Y plane size in bytes).
         */
        desc->fourcc                         = VA_FOURCC_P010;
        desc->objects[0].size                = isz ? isz : (uint32_t)(hs * vs * 3);
        /* Y plane */
        desc->layers[0].drm_format           = RK_DRM_FORMAT_R16;
        desc->layers[0].num_planes           = 1;
        desc->layers[0].object_index[0]      = 0;
        desc->layers[0].offset[0]            = 0;
        desc->layers[0].pitch[0]             = (uint32_t)(hs * 2);
        /* UV plane */
        desc->layers[1].drm_format           = RK_DRM_FORMAT_GR1616; /* was 0x36315247 ("GR16", not a fourcc) until v2.1.3 — the whole of KI-3 */
        desc->layers[1].num_planes           = 1;
        desc->layers[1].object_index[0]      = 0;
        desc->layers[1].offset[0]            = (uint32_t)(hs * vs * 2);
        desc->layers[1].pitch[0]             = (uint32_t)(hs * 2);
    } else {
        /*
         * NV12: 8-bit YUV 4:2:0 semi-planar.
         * Firefox (DMABufSurfaceYUV) expects num_layers == plane count, each
         * layer being a single-plane view of the buffer:
         *   layer 0 → DRM_FORMAT_R8   (Y,  8-bit luma)
         *   layer 1 → DRM_FORMAT_GR88 (UV, interleaved chroma, 2 bytes/px)
         */
        desc->fourcc                         = VA_FOURCC_NV12;
        desc->objects[0].size                = zc ? (uint32_t)zsize : isz ? isz : (uint32_t)(hs * vs * 3 / 2);
        /* Y plane */
        desc->layers[0].drm_format           = RK_DRM_FORMAT_R8;
        desc->layers[0].num_planes           = 1;
        desc->layers[0].object_index[0]      = 0;
        desc->layers[0].offset[0]            = 0;
        desc->layers[0].pitch[0]             = (uint32_t)hs;
        /* UV plane */
        desc->layers[1].drm_format           = RK_DRM_FORMAT_GR88;
        desc->layers[1].num_planes           = 1;
        desc->layers[1].object_index[0]      = 0;
        desc->layers[1].offset[0]            = (uint32_t)(hs * vs);
        desc->layers[1].pitch[0]             = (uint32_t)hs;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_QueryImageFormats(VADriverContextP ctx,
                                      VAImageFormat *list, int *n) {
    (void)ctx;
    list[0].fourcc         = VA_FOURCC_NV12;
    list[0].byte_order     = VA_LSB_FIRST;
    list[0].bits_per_pixel = 12;
    list[1].fourcc         = VA_FOURCC_P010;
    list[1].byte_order     = VA_LSB_FIRST;
    list[1].bits_per_pixel = 24;
    *n = 2;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_CreateImage(VADriverContextP ctx,
                                VAImageFormat *format,
                                int width, int height,
                                VAImage *image) {
    RKDriver *d = drv_from_ctx(ctx);
    (void)format;

    VABufferID buf_id;
    /* P010 images carry uint16 samples; size and pitches are in BYTES. */
    unsigned int bpp    = (format && format->fourcc == VA_FOURCC_P010) ? 2u : 1u;
    /* a VAImage states its size as an unsigned int, and the copies do their arithmetic in int */
    if (width < 0 || height < 0 || ((uint64_t)width + 15) * bpp * (((uint64_t)height * 3 + 1) / 2) > INT_MAX)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    unsigned int stride = (unsigned int)((width + 15) & ~15) * bpp;
    unsigned int size   = stride * (unsigned int)height + stride * (((unsigned int)height + 1) / 2);   /* ceil(h / 2) chroma rows */
    VAStatus st = rk_CreateBuffer(ctx, 0, VAImageBufferType, size, 1,
                                  NULL, &buf_id);
    if (st != VA_STATUS_SUCCESS) return st;
    { RKBuffer *ib = buffer_by_id(drv_from_ctx(ctx), buf_id); if (ib) { ib->img_w = (unsigned short)width; ib->img_h = (unsigned short)height; } }

    memset(image, 0, sizeof(*image));
    image->image_id    = buf_id; /* reuse buf_id as image_id for simplicity */
    image->buf         = buf_id;
    image->format      = *format;
    image->width       = (unsigned short)width;
    image->height      = (unsigned short)height;
    image->num_planes  = 2;
    image->pitches[0]  = stride;
    image->pitches[1]  = stride;
    image->offsets[0]  = 0;
    image->offsets[1]  = stride * (unsigned int)height;
    image->data_size   = size;
    (void)d;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_DeriveImage(VADriverContextP ctx,
                                VASurfaceID sid, VAImage *image) {
    /* Map the surface's own memory as a VAImage.  This is what VLC's GL
     * interop and ffmpeg's hwframe transfer call; both fail without it.
     * The decode path has already written this buffer in exactly the layout
     * reported here: NV12 for 8-bit, true P010 for 10-bit (the NV15 repack
     * runs before the frame is published), both at the surface's own stride.
     * The image buffer BORROWS the MPP mapping - it must not be freed. */
    RKDriver  *d = drv_from_ctx(ctx);
    RKSurface *s = surface_by_id(d, sid);
    if (!s || !s->priv_buf) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&s->lock); zc_image_locked(d, s, sid); pthread_mutex_unlock(&s->lock);   /* zero-copy evidence */
    surface_zc_materialize(d, s, true);      /* the image aliases priv_buf */

    void *ptr = mpp_buffer_get_ptr(s->priv_buf);
    if (!ptr) return VA_STATUS_ERROR_INVALID_SURFACE;

    bool i10 = surf_is_10bit(s);
    int  bpp = i10 ? 2 : 1;
    int  hs  = (s->hstride ? s->hstride : s->width) * bpp;   /* bytes per row */
    int  vs  = s->vstride ? s->vstride : s->height;

    VABufferID buf_id;
    VAStatus st = rk_CreateBuffer(ctx, 0, VAImageBufferType, 1, 1, NULL, &buf_id);
    if (st != VA_STATUS_SUCCESS) return st;
    RKBuffer *b = buffer_by_id(d, buf_id);
    if (!b) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    free(b->data);
    b->data     = ptr;          /* alias the decoded surface */
    b->borrowed = true;
    /* vs luma rows and ceil(vs / 2) chroma rows (an imported buffer may have an odd number of rows); size_t because a
       10-bit row is twice as long: past int before the buffer's size is */
    b->size     = (unsigned int)((size_t)hs * vs + (size_t)hs * ((vs + 1) / 2));
    /* an imported surface: the client's buffer may end before vstride / 2 chroma rows */
    if (s->imported && (size_t)b->size > s->imp_size) b->size = (unsigned int)s->imp_size;

    memset(image, 0, sizeof(*image));
    image->image_id           = buf_id;
    image->buf                = buf_id;
    image->format.fourcc      = i10 ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    image->format.byte_order  = VA_LSB_FIRST;
    image->format.bits_per_pixel = i10 ? 24 : 12;
    image->width              = (unsigned short)s->width;
    image->height             = (unsigned short)s->height;
    image->num_planes         = 2;
    image->pitches[0]         = (unsigned int)hs;
    image->pitches[1]         = (unsigned int)hs;
    image->offsets[0]         = 0;
    image->offsets[1]         = (unsigned int)(hs * vs);
    image->data_size          = b->size;
    LOG("DeriveImage: surface=0x%x %dx%d %s pitch=%d -> image=0x%x",
        sid, s->width, s->height, i10 ? "P010" : "NV12", hs, (unsigned)buf_id);
    return VA_STATUS_SUCCESS;
}


static VAStatus rk_DestroyImage(VADriverContextP ctx, VAImageID id) {
    return rk_DestroyBuffer(ctx, (VABufferID)id);
}

/* ── stub implementations ────────────────────────────────────── */

/* Suppress -Wunused-parameter for pure stub functions */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static VAStatus rk_SetImagePalette(VADriverContextP ctx, VAImageID image,
                                    unsigned char *palette)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_GetImage(VADriverContextP ctx, VASurfaceID surface_id,
                             int x, int y, unsigned int w,
                             unsigned int h, VAImageID image_id)
{
    (void)x; (void)y; (void)w; (void)h;
    RKDriver  *d  = drv_from_ctx(ctx);
    RKSurface *s  = surface_by_id(d, surface_id);
    RKBuffer  *ib = buffer_by_id(d, (VABufferID)image_id);
    if (!s || !ib || !s->priv_buf || !ib->data) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&s->lock); zc_image_locked(d, s, surface_id); pthread_mutex_unlock(&s->lock);   /* zero-copy evidence */
    surface_zc_materialize(d, s, true);      /* read from priv_buf below */

    int hs  = s->hstride ? s->hstride : s->width;
    int vs  = s->vstride ? s->vstride : s->height;
    bool i10 = surf_is_10bit(s);
    int bpp  = i10 ? 2 : 1;
    /* The image has its own size (what the client asked vaCreateImage for) and stride ((width+15)&~15, as in
       rk_CreateImage); the surface may hold a picture of another size after an AV1 sequence change.  Copy the
       overlap only — never past either buffer (libaom av1-1-b8-03-sizeup corrupted the heap here). */
    int img_w  = ib->img_w ? ib->img_w : s->width, img_h = ib->img_h ? ib->img_h : s->height;
    int img_hs = (int)(((unsigned int)img_w + 15u) & ~15u) * bpp;
    int rows   = img_h < s->height ? img_h : s->height; if (rows > vs) rows = vs;
    size_t row = (size_t)(img_hs < hs * bpp ? img_hs : hs * bpp);
    int uv_rows = (rows + 1) / 2;                /* an odd picture has ceil(h / 2) chroma rows */
    int src_uv  = s->imported ? (int)((s->imp_size - (size_t)hs * vs * bpp) / ((size_t)hs * bpp)) : vs / 2;
    if (uv_rows > src_uv) uv_rows = src_uv;
    if ((size_t)img_hs * (size_t)img_h + (size_t)img_hs * (size_t)uv_rows > ib->size) return VA_STATUS_ERROR_INVALID_IMAGE;

    const uint8_t *sp = (const uint8_t *)mpp_buffer_get_ptr(s->priv_buf);
    uint8_t       *dp = (uint8_t *)ib->data;
    /* Y plane */
    for (int r = 0; r < rows; r++)
        memcpy(dp + (size_t)r * img_hs, sp + (size_t)r * hs * bpp, row);
    /* UV plane: src at hs*vs, dst at img_hs*img_h */
    const uint8_t *su = sp + (size_t)hs * vs * bpp;
    uint8_t       *du = dp + (size_t)img_hs * img_h;
    for (int r = 0; r < uv_rows; r++)
        memcpy(du + (size_t)r * img_hs, su + (size_t)r * hs * bpp, row);
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_PutImage(VADriverContextP ctx, VASurfaceID surface,
                             VAImageID image, int src_x, int src_y,
                             unsigned int src_width, unsigned int src_height,
                             int dest_x, int dest_y,
                             unsigned int dest_width, unsigned int dest_height)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_QuerySubpicFmts(VADriverContextP ctx,
                                    VAImageFormat *format_list,
                                    unsigned int *flags,
                                    unsigned int *num_formats)
{ *num_formats = 0; return VA_STATUS_SUCCESS; }

static VAStatus rk_CreateSubpicture(VADriverContextP ctx,
                                     VAImageID image,
                                     VASubpictureID *subpicture)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_DestroySubpicture(VADriverContextP ctx,
                                      VASubpictureID subpicture)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_SetSubpicImage(VADriverContextP ctx,
                                   VASubpictureID subpicture, VAImageID image)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_SetSubpicChromakey(VADriverContextP ctx,
                                       VASubpictureID subpicture,
                                       unsigned int chromakey_min,
                                       unsigned int chromakey_max,
                                       unsigned int chromakey_mask)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_SetSubpicAlpha(VADriverContextP ctx,
                                   VASubpictureID subpicture, float global_alpha)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_AssociateSubpic(VADriverContextP ctx,
                                    VASubpictureID subpicture,
                                    VASurfaceID *target_surfaces, int num_surfaces,
                                    short src_x, short src_y,
                                    unsigned short src_width, unsigned short src_height,
                                    short dest_x, short dest_y,
                                    unsigned short dest_width, unsigned short dest_height,
                                    unsigned int flags)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_DeassociateSubpic(VADriverContextP ctx,
                                      VASubpictureID subpicture,
                                      VASurfaceID *target_surfaces, int num_surfaces)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_QueryDisplayAttrs(VADriverContextP ctx,
                                      VADisplayAttribute *attr_list,
                                      int *num_attributes)
{ *num_attributes = 0; return VA_STATUS_SUCCESS; }

static VAStatus rk_GetDisplayAttrs(VADriverContextP ctx,
                                    VADisplayAttribute *attr_list, int num_attributes)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_SetDisplayAttrs(VADriverContextP ctx,
                                    VADisplayAttribute *attr_list, int num_attributes)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_BufferInfo(VADriverContextP ctx, VABufferID buf_id,
                               VABufferType *type, unsigned int *size,
                               unsigned int *num_elements)
{
    RKDriver *d = drv_from_ctx(ctx);
    RKBuffer *b = buffer_by_id(d, buf_id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (type)         *type         = b->type;
    if (size)         *size         = b->size;
    if (num_elements) *num_elements = b->num_elements;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_LockSurface(VADriverContextP ctx, VASurfaceID surface,
                                unsigned int *fourcc,
                                unsigned int *luma_stride,
                                unsigned int *chroma_u_stride,
                                unsigned int *chroma_v_stride,
                                unsigned int *luma_offset,
                                unsigned int *chroma_u_offset,
                                unsigned int *chroma_v_offset,
                                unsigned int *buffer_name, void **buffer)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_UnlockSurface(VADriverContextP ctx, VASurfaceID surface)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_QuerySurfaceAttrs(VADriverContextP ctx, VAConfigID config,
                                      VASurfaceAttrib *attrib_list,
                                      unsigned int *num_attribs)
{
    LOG("QuerySurfaceAttributes: config=0x%x list=%s",
        config, attrib_list ? "provided" : "NULL (query count)");

    /* Firefox calls this twice: first with NULL to get count, then with buffer */
    const unsigned int n = hide_10bit() ? 6 : 7;     /* RKVA_HIDE_10BIT: no P010 entry */
    if (!attrib_list) {
        *num_attribs = n;
        return VA_STATUS_SUCCESS;
    }
    if (*num_attribs < n) {
        *num_attribs = n;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }

    unsigned k = 0;
    /* Pixel format: NV12 (8-bit) */
    attrib_list[k].type              = VASurfaceAttribPixelFormat;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = VA_FOURCC_NV12;
    k++;

    /* Pixel format: P010 (10-bit) — not under RKVA_HIDE_10BIT */
    if (!hide_10bit()) {
        attrib_list[k].type              = VASurfaceAttribPixelFormat;
        attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
        attrib_list[k].value.type        = VAGenericValueTypeInteger;
        attrib_list[k].value.value.i     = VA_FOURCC_P010;
        k++;
    }

    /* Memory type: VA-managed, and a client's dma-buf imported as the surface -- DRM PRIME 2 or the older DRM PRIME
       descriptor (rk_CreateSurfaces2; Chromium sends DRM PRIME to a driver it does not know by name).  DRM PRIME 2
       must stay in the list: Firefox checks for it before it tries hardware decode. */
    attrib_list[k].type              = VASurfaceAttribMemoryType;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE |
                                       VA_SURFACE_ATTRIB_SETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = (int)(VA_SURFACE_ATTRIB_MEM_TYPE_VA |
                                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME |
                                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
    k++;

    /* Max resolution */
    attrib_list[k].type              = VASurfaceAttribMaxWidth;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = 7680;
    k++;

    attrib_list[k].type              = VASurfaceAttribMaxHeight;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = 4320;
    k++;

    attrib_list[k].type              = VASurfaceAttribMinWidth;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = 16;
    k++;

    attrib_list[k].type              = VASurfaceAttribMinHeight;
    attrib_list[k].flags             = VA_SURFACE_ATTRIB_GETTABLE;
    attrib_list[k].value.type        = VAGenericValueTypeInteger;
    attrib_list[k].value.value.i     = 16;
    k++;

    *num_attribs = k;
    LOG("QuerySurfaceAttributes: returned %u attribs (NV12%s, DRM_PRIME, DRM_PRIME_2)", n, hide_10bit() ? "" : ", P010");
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_AcquireBufferHandle(VADriverContextP ctx,
                                        VABufferID buf_id, VABufferInfo *buf_info)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_ReleaseBufferHandle(VADriverContextP ctx, VABufferID buf_id)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_CreateMFContext(VADriverContextP ctx,
                                    VAMFContextID *mfe_context)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_MFAddContext(VADriverContextP ctx,
                                 VAMFContextID mf_context, VAContextID context)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_MFReleaseContext(VADriverContextP ctx,
                                     VAMFContextID mf_context, VAContextID context)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_MFSubmit(VADriverContextP ctx, VAMFContextID mf_context,
                             VAContextID *contexts, int num_contexts)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_QueryProcessingRate(VADriverContextP ctx,
                                        VAConfigID config_id,
                                        VAProcessingRateParameter *proc_buf,
                                        unsigned int *processing_rate)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

static VAStatus rk_SyncBuffer(VADriverContextP ctx, VABufferID buf_id,
                               uint64_t timeout_ns)
{ return VA_STATUS_SUCCESS; }

static VAStatus rk_Copy(VADriverContextP ctx, VACopyObject *dst,
                         VACopyObject *src, VACopyOption option)
{ return VA_STATUS_ERROR_UNIMPLEMENTED; }

#pragma GCC diagnostic pop

static VAStatus rk_PutSurface(VADriverContextP ctx, VASurfaceID s,
                               void *draw, short sx, short sy,
                               unsigned short sw, unsigned short sh,
                               short dx, short dy,
                               unsigned short dw, unsigned short dh,
                               VARectangle *clips, unsigned int nc,
                               unsigned int flags) {
    (void)ctx;(void)s;(void)draw;(void)sx;(void)sy;(void)sw;(void)sh;
    (void)dx;(void)dy;(void)dw;(void)dh;(void)clips;(void)nc;(void)flags;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_QuerySurfaceError(VADriverContextP ctx, VASurfaceID s,
                                      VAStatus err, void **info) {
    (void)ctx;(void)s;(void)err; *info = NULL;
    return VA_STATUS_SUCCESS;
}

static VAStatus rk_CreateBuffer2(VADriverContextP ctx, VAContextID context,
                                  VABufferType type,
                                  unsigned int w, unsigned int h,
                                  unsigned int *unit_size,
                                  unsigned int *pitch,
                                  VABufferID *id) {
    unsigned int stride = (w + 15) & ~15;
    unsigned int size   = stride * h;
    if (unit_size) *unit_size = size;
    if (pitch)     *pitch     = stride;
    return rk_CreateBuffer(ctx, context, type, size, 1, NULL, id);
}

static VAStatus rk_GetSurfaceAttributes(VADriverContextP ctx,
                                         VAConfigID config,
                                         VASurfaceAttrib *list,
                                         unsigned int n) {
    (void)ctx;(void)config;(void)list;(void)n;
    return VA_STATUS_SUCCESS;
}

/* ── driver init ─────────────────────────────────────────────── */

VAStatus __vaDriverInit_1_20(VADriverContextP ctx)  /* NOLINT */
{
    log_init();
    LOG("__vaDriverInit_1_20: entry");
    h264_client_adds_qp_bd_offset();   /* decide now: Chromium loads the driver before its GPU sandbox closes /proc */
    vpp_client_detect();               /* the same, for the video processing entrypoint (vpp_offered) */
    LOG("vpp: video processing %s (RKVA_VPP %s, client %s)", vpp_offered() ? "offered" : "not offered",
        vpp_mode() == 2 ? "on for every client" : vpp_mode() == 0 ? "off" : "unset or auto",
        g_vpp_client == 1 ? "recognised as Chromium" : g_vpp_client == 0 ? "not Chromium" : "unknown: its command line cannot be read");
    RKDriver *d = calloc(1, sizeof(*d));
    if (!d) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    ctx->pDriverData = d;
    pthread_mutex_init(&d->buf_lock, NULL);
    pthread_mutex_init(&d->obj_lock, NULL);
    pthread_mutex_init(&d->zc_lock, NULL);
    for (int i = 0; i < MAX_CONTEXTS; i++) {
        pthread_mutex_init(&d->contexts[i].out_lock, NULL);   /* live as long as the driver (see RKContext) */
        pthread_mutex_init(&d->contexts[i].av1_lock, NULL);
    }

    ctx->version_major        = VA_MAJOR_VERSION;
    ctx->version_minor        = VA_MINOR_VERSION;
    ctx->max_profiles         = 16;
    ctx->max_entrypoints      = 4;
    ctx->max_attributes       = 8;
    ctx->max_image_formats    = 4;
    ctx->max_subpic_formats   = 4;
    ctx->max_display_attributes = 4;
    ctx->str_vendor           = "Rockchip MPP VA-API Driver 7.5.0 Number Nine \"Ticket to Ride\" (defcom5)";

    struct VADriverVTable *v = ctx->vtable;
    v->vaTerminate                = rk_Terminate;
    v->vaQueryConfigProfiles      = rk_QueryConfigProfiles;
    v->vaQueryConfigEntrypoints   = rk_QueryConfigEntrypoints;
    v->vaGetConfigAttributes      = rk_GetConfigAttributes;
    v->vaCreateConfig             = rk_CreateConfig;
    v->vaDestroyConfig            = rk_DestroyConfig;
    v->vaQueryConfigAttributes    = rk_QueryConfigAttributes;
    v->vaCreateSurfaces           = rk_CreateSurfaces;
    v->vaDestroySurfaces          = rk_DestroySurfaces;
    v->vaCreateContext            = rk_CreateContext;
    v->vaDestroyContext           = rk_DestroyContext;
    v->vaCreateBuffer             = rk_CreateBuffer;
    v->vaBufferSetNumElements     = rk_BufferSetNumElements;
    v->vaMapBuffer                = rk_MapBuffer;
    v->vaUnmapBuffer              = rk_UnmapBuffer;
    v->vaDestroyBuffer            = rk_DestroyBuffer;
    v->vaBeginPicture             = rk_BeginPicture;
    v->vaRenderPicture            = rk_RenderPicture;
    v->vaEndPicture               = rk_EndPicture;
    v->vaSyncSurface              = rk_SyncSurface;
    v->vaQuerySurfaceStatus       = rk_QuerySurfaceStatus;
    v->vaQuerySurfaceError        = rk_QuerySurfaceError;
    v->vaPutSurface               = rk_PutSurface;
    v->vaQueryImageFormats        = rk_QueryImageFormats;
    v->vaCreateImage              = rk_CreateImage;
    v->vaDeriveImage              = rk_DeriveImage;
    v->vaDestroyImage             = rk_DestroyImage;
    v->vaSetImagePalette          = rk_SetImagePalette;
    v->vaGetImage                 = rk_GetImage;
    v->vaPutImage                 = rk_PutImage;
    v->vaQuerySubpictureFormats   = rk_QuerySubpicFmts;
    v->vaCreateSubpicture         = rk_CreateSubpicture;
    v->vaDestroySubpicture        = rk_DestroySubpicture;
    v->vaSetSubpictureImage       = rk_SetSubpicImage;
    v->vaSetSubpictureChromakey   = rk_SetSubpicChromakey;
    v->vaSetSubpictureGlobalAlpha = rk_SetSubpicAlpha;
    v->vaAssociateSubpicture      = rk_AssociateSubpic;
    v->vaDeassociateSubpicture    = rk_DeassociateSubpic;
    v->vaQueryDisplayAttributes   = rk_QueryDisplayAttrs;
    v->vaGetDisplayAttributes     = rk_GetDisplayAttrs;
    v->vaSetDisplayAttributes     = rk_SetDisplayAttrs;
    v->vaBufferInfo               = rk_BufferInfo;
    v->vaLockSurface              = rk_LockSurface;
    v->vaUnlockSurface            = rk_UnlockSurface;
    v->vaGetSurfaceAttributes     = rk_GetSurfaceAttributes;
    v->vaCreateSurfaces2          = rk_CreateSurfaces2;
    v->vaQuerySurfaceAttributes   = rk_QuerySurfaceAttrs;
    v->vaAcquireBufferHandle      = rk_AcquireBufferHandle;
    v->vaReleaseBufferHandle      = rk_ReleaseBufferHandle;
    v->vaCreateMFContext          = rk_CreateMFContext;
    v->vaMFAddContext             = rk_MFAddContext;
    v->vaMFReleaseContext         = rk_MFReleaseContext;
    v->vaMFSubmit                 = rk_MFSubmit;
    v->vaCreateBuffer2            = rk_CreateBuffer2;
    v->vaQueryProcessingRate      = rk_QueryProcessingRate;
    v->vaExportSurfaceHandle      = rk_ExportSurfaceHandle;
    v->vaSyncSurface2             = rk_SyncSurface2;
    v->vaSyncBuffer               = rk_SyncBuffer;
    v->vaCopy                     = rk_Copy;
    /* the capability queries of the video processing entrypoint, for the clients that are offered it; libva answers
       "unimplemented" for the others, as it did before the entrypoint existed */
    if (ctx->vtable_vpp && vpp_offered()) {
        ctx->vtable_vpp->version                      = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters      = rk_QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps   = rk_QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = rk_QueryVideoProcPipelineCaps;
    }

    LOG("driver init OK — Rockchip RK3588 MPP");
    return VA_STATUS_SUCCESS;
}
