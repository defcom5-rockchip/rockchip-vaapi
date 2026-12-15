/* va-vpp — the video processing entrypoint (VAProfileNone / VAEntrypointVideoProc), used the way Chromium uses it.
 *
 * From version 160 on Chromium clears every surface it allocates or imports for a decoder with a video processing
 * blit from a 16x16 surface of zeros (VaapiVideoDecoder::ClearVASurfaceWithVpp), and stops decoding in hardware
 * ("Failed to clear VASurface with VPP") when a driver cannot do that.  This test makes the same VA calls, in the
 * same order and with the same arguments, without a browser, and then tries what Chromium does not:
 *
 *   menu        VAProfileNone is listed with the one entrypoint VideoProc, its RT formats are those of the surfaces,
 *               a config can be made the two ways Chromium makes it, vaQueryConfigAttributes answers a caller that
 *               passes an uninitialised count (Chromium does), and the surface attributes carry a size and formats
 *   clear       Chromium's sequence, export path: a 16x16 surface of zeros uploaded through vaDeriveImage; surfaces
 *               allocated with the decoder and VPP-write usage hints, synced and exported; each cleared with one blit
 *               and synced.  Seen through the export, the picture must be zero and every other byte of the buffer
 *               as it was
 *   re-import   Chromium's sequence, import path: those surfaces destroyed, their dma-bufs imported again as new
 *               surfaces (DRM_PRIME, as Chromium does after it re-creates a decoder) and cleared: the same check, on
 *               the buffers the test still holds
 *   blits       a patterned source into targets of both depths: scaled up and down, a part into a part, with and
 *               without a background colour, two blits into one picture.  Every sample of the target buffer is
 *               compared with what the rule in src/vpp.h gives; padding and unused rows must be untouched
 *   refusals    what the driver does not do must fail, each with its status, and leave the target alone: filters,
 *               rotation, mirroring, blending, additional outputs, a colour or range conversion, a region outside
 *               the picture, source = target, unknown surfaces, a buffer of another type, calls out of order
 *   queries     vaQueryVideoProcFilters, vaQueryVideoProcFilterCaps, vaQueryVideoProcPipelineCaps
 *   contexts    many video processing contexts at once, the first refusal clean, and all eight decoders still
 *               available while they exist (a video processing context must not take a decoder's slot)
 *   threads     two contexts on two threads, one source
 *   leaks       the count of open file descriptors is the same before and after
 *
 * What this test cannot show:
 *   - Chromium itself.  The sequence is copied from its source (media/gpu/vaapi, tag 161.0.8205.1); a browser of
 *     version 160 or newer playing a video in hardware is the check that counts.
 *   - Decoding into a cleared surface: tests/va-import-surfaces.c does that in its pool stage when the driver offers
 *     the entrypoint (tests/va-vpp.sh runs it afterwards).
 *   - A blit whose source or target is still being decoded, or holds a zero-copy frame: nothing is decoded here.
 *   - GPU readers of a target: nothing here reads a buffer through the GPU, so the bounded wait never waits.
 *   - That the driver recognises a real Chromium: `--type=gpu-process` on this program's command line only shows that
 *     the rule works on a command line that contains it.
 * Whatever a run could not check is named on its last line.
 *
 * Build (on the board):
 *   cc -O2 -Wall -o va-vpp tests/va-vpp.c -lva -lva-drm -lpthread
 * Run:
 *   RKVA_VPP=1 LIBVA_DRIVER_NAME=rockchip [LIBVA_DRIVERS_PATH=dir] ./va-vpp
 *   ./va-vpp --type=gpu-process     the same with RKVA_VPP unset: the driver takes this process for Chromium's
 *   ./va-vpp --menu-only            the menu and one clear only
 *   ./va-vpp --expect-absent        the opposite check: the entrypoint must NOT be offered (RKVA_VPP=0, or unset
 *                                   for a client that is not Chromium), and the menu must be the one of 5.0.0
 * Environment: VA_DRM_NODE=/dev/dri/renderD12x picks the DRM node; RKVA_HIDE_10BIT as for the driver (the test then
 * expects no P010); VA_VPP_NO_DECODERS=1 leaves out the decoder half of the contexts stage.
 * Exit status: 0 = PASS, 1 = FAIL, 77 = could not run (no VA display).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#define SENTINEL 0xa5
#define SKIP     77

static int failures;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;      /* two threads report in the last stage */
#define FAIL(...) do { pthread_mutex_lock(&out_lock); printf("  FAIL: " __VA_ARGS__); printf("\n"); failures++; pthread_mutex_unlock(&out_lock); } while (0)
#define OK(...)   do { pthread_mutex_lock(&out_lock); printf("  ok:   " __VA_ARGS__); printf("\n"); pthread_mutex_unlock(&out_lock); } while (0)

static char not_run[512];
static void note_not_run(const char *what) {
    if (strstr(not_run, what)) return;
    size_t n = strlen(not_run);
    snprintf(not_run + n, sizeof not_run - n, "%s%s", n ? "; " : "", what);
    printf("  note: not run: %s\n", what);
}

static int nfds(void) {
    int n = 0; DIR *d = opendir("/proc/self/fd"); struct dirent *e;
    if (!d) return -1;
    while ((e = readdir(d))) if (e->d_name[0] != '.') n++;
    closedir(d);
    return n - 1;                                         /* the directory's own descriptor */
}
static long long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000000LL + t.tv_nsec / 1000; }

static VADisplay dpy;
static bool hide10;                                       /* RKVA_HIDE_10BIT is set: the driver offers no P010 */

/* ── a picture in a buffer, as the test reads and writes it ─────────────────────────────────────── */
typedef struct {
    uint8_t *p;
    size_t   size;                       /* the whole buffer */
    uint32_t pitch, uv;                  /* bytes per row (both planes); byte offset of the chroma plane */
    bool     ten;                        /* P010, else NV12 */
    int      w, h;
} Pic;
typedef struct { int x, y, w, h; } Rect;

static unsigned get_y(const Pic *q, int x, int y) {
    const uint8_t *r = q->p + (size_t)y * q->pitch;
    return q->ten ? (unsigned)r[2 * x] | (unsigned)r[2 * x + 1] << 8 : r[x];
}
static unsigned get_c(const Pic *q, int cx, int cy, int k) {
    const uint8_t *r = q->p + q->uv + (size_t)cy * q->pitch;
    return q->ten ? (unsigned)r[4 * cx + 2 * k] | (unsigned)r[4 * cx + 2 * k + 1] << 8 : r[2 * cx + k];
}
static void put_y(const Pic *q, int x, int y, unsigned v) {
    uint8_t *r = q->p + (size_t)y * q->pitch;
    if (q->ten) { r[2 * x] = (uint8_t)v; r[2 * x + 1] = (uint8_t)(v >> 8); } else r[x] = (uint8_t)v;
}
static void put_c(const Pic *q, int cx, int cy, int k, unsigned v) {
    uint8_t *r = q->p + q->uv + (size_t)cy * q->pitch;
    if (q->ten) { r[4 * cx + 2 * k] = (uint8_t)v; r[4 * cx + 2 * k + 1] = (uint8_t)(v >> 8); } else r[2 * cx + k] = (uint8_t)v;
}

/* the source pattern: every sample differs from its neighbours; a 10-bit sample also has its two low bits set from
   its position, so a copy that keeps only eight bits shows */
static unsigned pat_y(bool ten, int x, int y) {
    unsigned v = (unsigned)(x * 3 + y * 5 + 7) & 0xff;
    return ten ? v << 8 | ((unsigned)(x * 13 + y * 17) & 3) << 6 : v;
}
static unsigned pat_c(bool ten, int cx, int cy, int k) {
    unsigned v = (unsigned)(k ? cx * 5 + cy * 11 + 2 : cx * 7 + cy * 3 + 1) & 0xff;
    return ten ? v << 8 | ((unsigned)(cx * 3 + cy * 7 + k) & 3) << 6 : v;
}
static void pattern(const Pic *q) {
    for (int y = 0; y < q->h; y++) for (int x = 0; x < q->w; x++) put_y(q, x, y, pat_y(q->ten, x, y));
    for (int cy = 0; cy < (q->h + 1) / 2; cy++) for (int cx = 0; cx < (q->w + 1) / 2; cx++)
        for (int k = 0; k < 2; k++) put_c(q, cx, cy, k, pat_c(q->ten, cx, cy, k));
}

/* ── what a target must hold after its blits ───────────────────────────────────────────────────── */
typedef struct {
    int     n;                           /* blits, in order: a later one covers an earlier one */
    Rect    sr[2], dr[2];
    bool    zero;                        /* the source is all zero (Chromium's clear), else the pattern */
    bool    sten;                        /* the source's depth */
    bool    bg;                          /* outside the first blit's region: the background colour, else untouched */
    int     by, bcb, bcr;                /* that colour, 8-bit values; one step either way is accepted */
} Want;

/* the source unit under the centre of destination unit i (of n), for m source units from o: the rule in src/vpp.h */
static int under(int o, int n, int m, int i) { return o + (int)(((long long)(2 * i + 1) * m) / (2LL * n)); }
static int c0(int o) { return o / 2; }                              /* a region's chroma footprint: first unit ... */
static int cn(int o, int n) { return (o + n + 1) / 2 - o / 2; }     /* ... and how many */
static unsigned depth(unsigned v, bool from_ten, bool to_ten) { return from_ten == to_ten ? v : to_ten ? v << 8 : v >> 8; }

#define UNTOUCHED (-1L)
#define BACKGROUND(v) (-2L - (long)(v))                   /* an 8-bit background value, accepted one step either way */
static long want_y(const Want *w, const Pic *d, int x, int y) {
    if (x >= d->w || y >= d->h) return UNTOUCHED;         /* padding, unused rows */
    for (int k = w->n - 1; k >= 0; k--) {
        Rect s = w->sr[k], r = w->dr[k];
        if (x < r.x || x >= r.x + r.w || y < r.y || y >= r.y + r.h) continue;
        if (w->zero) return 0;
        return (long)depth(pat_y(w->sten, under(s.x, r.w, s.w, x - r.x), under(s.y, r.h, s.h, y - r.y)), w->sten, d->ten);
    }
    return w->bg ? BACKGROUND(w->by) : UNTOUCHED;
}
static long want_c(const Want *w, const Pic *d, int cx, int cy, int k) {
    if (cx >= (d->w + 1) / 2 || cy >= (d->h + 1) / 2) return UNTOUCHED;
    for (int i = w->n - 1; i >= 0; i--) {
        Rect s = w->sr[i], r = w->dr[i];
        int rx = c0(r.x), rw = cn(r.x, r.w), ry = c0(r.y), rh = cn(r.y, r.h);
        if (cx < rx || cx >= rx + rw || cy < ry || cy >= ry + rh) continue;
        if (w->zero) return 0;
        return (long)depth(pat_c(w->sten, under(c0(s.x), rw, cn(s.x, s.w), cx - rx), under(c0(s.y), rh, cn(s.y, s.h), cy - ry), k), w->sten, d->ten);
    }
    return w->bg ? BACKGROUND(k ? w->bcr : w->bcb) : UNTOUCHED;
}
static bool sample_ok(long want, unsigned got, bool ten) {
    unsigned untouched = ten ? SENTINEL | SENTINEL << 8 : SENTINEL;
    if (want == UNTOUCHED) return got == untouched;
    if (want <= -2L) {
        long v = -2L - want, g = ten ? (long)(got >> 8) : (long)got;
        return (!ten || (got & 0xff) == 0) && g >= v - 1 && g <= v + 1;
    }
    return (unsigned)want == got;
}

/* Every byte of the target's buffer against the expectation.  Returns the number of wrong samples. */
static long check_pic(const Pic *d, const Want *w, const char *what) {
    long bad = 0;
    int  bps = d->ten ? 2 : 1;
    int  cols = (int)(d->pitch / (unsigned)bps), ccols = cols / 2;
    int  yrows = (int)(d->uv / d->pitch), crows = (int)((d->size - d->uv) / d->pitch);
    for (int y = 0; y < yrows; y++)
        for (int x = 0; x < cols; x++) {
            long want = want_y(w, d, x, y); unsigned got = get_y(d, x, y);
            if (!sample_ok(want, got, d->ten) && bad++ == 0)
                FAIL("%s: luma %d,%d is 0x%x, expected %s0x%lx", what, x, y, got,
                     want == UNTOUCHED ? "untouched " : want <= -2L ? "background about " : "",
                     want == UNTOUCHED ? (long)(d->ten ? 0xa5a5 : 0xa5) : want <= -2L ? -2L - want : want);
        }
    for (int cy = 0; cy < crows; cy++)
        for (int cx = 0; cx < ccols; cx++)
            for (int k = 0; k < 2; k++) {
                long want = want_c(w, d, cx, cy, k); unsigned got = get_c(d, cx, cy, k);
                if (!sample_ok(want, got, d->ten) && bad++ == 0)
                    FAIL("%s: chroma %d,%d %s is 0x%x, expected %s0x%lx", what, cx, cy, k ? "Cr" : "Cb", got,
                         want == UNTOUCHED ? "untouched " : want <= -2L ? "background about " : "",
                         want == UNTOUCHED ? (long)(d->ten ? 0xa5a5 : 0xa5) : want <= -2L ? -2L - want : want);
            }
    for (size_t i = d->uv + (size_t)crows * d->pitch; i < d->size; i++)        /* what is left after the last whole row */
        if (d->p[i] != SENTINEL && bad++ == 0) FAIL("%s: byte %zu after the last row is 0x%x, expected untouched", what, i, d->p[i]);
    if (bad > 1) printf("        (%ld samples wrong in all)\n", bad);
    return bad;
}

/* ── surfaces ──────────────────────────────────────────────────────────────────────────────────── */
/* A driver-allocated surface read and written through vaDeriveImage: the image is the surface's own buffer. */
typedef struct { VASurfaceID sid; VAImage img; Pic pic; } Surf;

static int surf_make(int w, int h, bool ten, Surf *s) {
    memset(s, 0, sizeof *s);
    s->sid = VA_INVALID_SURFACE; s->img.image_id = VA_INVALID_ID;
    VAStatus st = vaCreateSurfaces(dpy, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, (unsigned)w, (unsigned)h, &s->sid, 1, NULL, 0);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateSurfaces %dx%d %s: %s", w, h, ten ? "P010" : "NV12", vaErrorStr(st)); return -1; }
    void *p = NULL;
    st = vaDeriveImage(dpy, s->sid, &s->img);
    if (st == VA_STATUS_SUCCESS) st = vaMapBuffer(dpy, s->img.buf, &p);
    if (st != VA_STATUS_SUCCESS || !p || s->img.format.fourcc != (ten ? VA_FOURCC_P010 : VA_FOURCC_NV12) ||
        s->img.num_planes != 2 || s->img.pitches[0] != s->img.pitches[1] || s->img.offsets[0] != 0) {
        FAIL("vaDeriveImage of a %dx%d %s surface: %s, fourcc 0x%x", w, h, ten ? "P010" : "NV12", vaErrorStr(st), s->img.format.fourcc);
        if (s->img.image_id != VA_INVALID_ID) vaDestroyImage(dpy, s->img.image_id);
        vaDestroySurfaces(dpy, &s->sid, 1);
        return -1;
    }
    s->pic = (Pic){ .p = p, .size = s->img.data_size, .pitch = s->img.pitches[0], .uv = s->img.offsets[1], .ten = ten, .w = w, .h = h };
    return 0;
}
static void surf_free(Surf *s) {
    if (s->sid == VA_INVALID_SURFACE) return;
    vaUnmapBuffer(dpy, s->img.buf);
    vaDestroyImage(dpy, s->img.image_id);
    vaDestroySurfaces(dpy, &s->sid, 1);
    s->sid = VA_INVALID_SURFACE;
}

/* A surface the way Chromium makes one for its frame pool (AllocateCustomFrame): one surface per call with the
   decoder and VPP-write usage hints, vaSyncSurface, vaExportSurfaceHandle.  The export is mapped: it is the buffer
   Chromium's GPU process samples, and the one it imports again later. */
typedef struct { VASurfaceID sid; int fd; Pic pic; } Frame;

static void cpu_access(int fd, bool begin, bool write) {
    struct dma_buf_sync s = { .flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | (write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ) };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}
static int frame_make(int w, int h, bool ten, Frame *f) {
    VASurfaceAttrib hint = { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                             .value = { .type = VAGenericValueTypeInteger,
                                        .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER | VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE } };
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d); memset(f, 0, sizeof *f); f->fd = -1; f->sid = VA_INVALID_SURFACE;
    VAStatus st = vaCreateSurfaces(dpy, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, (unsigned)w, (unsigned)h, &f->sid, 1, &hint, 1);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateSurfaces %dx%d with usage hints: %s", w, h, vaErrorStr(st)); return -1; }
    st = vaSyncSurface(dpy, f->sid);
    if (st == VA_STATUS_SUCCESS)
        st = vaExportSurfaceHandle(dpy, f->sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d);
    if (st != VA_STATUS_SUCCESS || d.num_objects != 1 || d.num_layers != 2 || !d.layers[0].pitch[0]) {
        FAIL("sync and export of a new %dx%d surface: %s (%u objects, %u layers)", w, h, vaErrorStr(st), d.num_objects, d.num_layers);
        for (unsigned k = 0; k < d.num_objects; k++) close(d.objects[k].fd);
        vaDestroySurfaces(dpy, &f->sid, 1); f->sid = VA_INVALID_SURFACE;
        return -1;
    }
    f->fd = d.objects[0].fd;
    off_t end = lseek(f->fd, 0, SEEK_END);
    size_t size = end > 0 ? (size_t)end : d.objects[0].size;
    uint8_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
    if (m == MAP_FAILED) {
        FAIL("the export of a %dx%d surface cannot be mapped for reading and writing: %s", w, h, strerror(errno));
        close(f->fd); f->fd = -1;
        vaDestroySurfaces(dpy, &f->sid, 1); f->sid = VA_INVALID_SURFACE;
        return -1;
    }
    f->pic = (Pic){ .p = m, .size = size, .pitch = d.layers[0].pitch[0], .uv = d.layers[1].offset[0], .ten = ten, .w = w, .h = h };
    return 0;
}
static void frame_free(Frame *f) {
    if (f->sid != VA_INVALID_SURFACE) vaDestroySurfaces(dpy, &f->sid, 1);
    if (f->pic.p) munmap(f->pic.p, f->pic.size);
    if (f->fd >= 0) close(f->fd);
    memset(f, 0, sizeof *f); f->fd = -1; f->sid = VA_INVALID_SURFACE;
}
static void frame_fill(Frame *f) {                       /* what a pooled buffer holds before a clear: anything but zeros */
    cpu_access(f->fd, true, true);
    memset(f->pic.p, SENTINEL, f->pic.size);
    cpu_access(f->fd, false, true);
}
/* The pooled buffer imported again as a new surface: the descriptor and attributes Chromium sends for a driver it
   does not know by name (VaapiWrapper::CreateVASurfaceForPixmap, DRM_PRIME). */
static VAStatus frame_import(Frame *f) {
    VASurfaceAttribExternalBuffers e; uintptr_t fd1 = (uintptr_t)f->fd;
    memset(&e, 0, sizeof e);
    e.pixel_format = f->pic.ten ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    e.width = (uint32_t)f->pic.w; e.height = (uint32_t)f->pic.h;
    e.data_size = (uint32_t)f->pic.size;                  /* Chromium states the file's size */
    e.num_planes = 2;
    e.pitches[0] = e.pitches[1] = f->pic.pitch;
    e.offsets[0] = 0; e.offsets[1] = f->pic.uv;
    e.buffers = &fd1; e.num_buffers = 1;
    VASurfaceAttrib a[2];
    a[0].type = VASurfaceAttribMemoryType; a[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[0].value.type = VAGenericValueTypeInteger; a[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    a[1].type = VASurfaceAttribExternalBufferDescriptor; a[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[1].value.type = VAGenericValueTypePointer; a[1].value.value.p = &e;
    return vaCreateSurfaces(dpy, f->pic.ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, (unsigned)f->pic.w, (unsigned)f->pic.h, &f->sid, 1, a, 2);
}

/* ── Chromium's video processing wrapper ───────────────────────────────────────────────────────── */
typedef struct {
    VAConfigID  cfg;
    VAContextID ctx;
    VASurfaceID zero;                    /* vpp_clear_surface_: 16x16, all zero */
    VABufferID  buf;                     /* va_buffer_for_vpp_: made at the first blit, mapped again for each one */
} Cr;

/* VaapiWrapper::Create(kVideoProcess, VAProfileNone) + CreateContext(gfx::Size()) */
static int cr_open(Cr *c) {
    c->cfg = VA_INVALID_ID; c->ctx = VA_INVALID_ID; c->zero = VA_INVALID_SURFACE; c->buf = VA_INVALID_ID;
    VAStatus st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &c->cfg);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateConfig(VAProfileNone, VideoProc): %s", vaErrorStr(st)); return -1; }
    st = vaCreateContext(dpy, c->cfg, 0, 0, 0, NULL, 0, &c->ctx);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateContext for video processing (size 0x0, no targets): %s", vaErrorStr(st)); vaDestroyConfig(dpy, c->cfg); c->cfg = VA_INVALID_ID; return -1; }
    return 0;
}
static void cr_close(Cr *c) {
    if (c->buf != VA_INVALID_ID) vaDestroyBuffer(dpy, c->buf);
    if (c->ctx != VA_INVALID_ID) vaDestroyContext(dpy, c->ctx);
    if (c->zero != VA_INVALID_SURFACE) vaDestroySurfaces(dpy, &c->zero, 1);
    if (c->cfg != VA_INVALID_ID) vaDestroyConfig(dpy, c->cfg);
    c->cfg = VA_INVALID_ID; c->ctx = VA_INVALID_ID; c->zero = VA_INVALID_SURFACE; c->buf = VA_INVALID_ID;
}
/* The clear surface: CreateVASurfaceWithUsageHints(YUV420, 16x16, VPP read), UploadVideoFrameToSurface of a
   zero-initialised I420 frame (vaDeriveImage, which must give NV12, map, write, unmap, destroy), vaSyncSurface. */
static int cr_zero_surface(Cr *c) {
    VASurfaceAttrib hint = { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                             .value = { .type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_VPP_READ } };
    VAStatus st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 16, 16, &c->zero, 1, &hint, 1);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateSurfaces 16x16 with the VPP-read hint: %s", vaErrorStr(st)); c->zero = VA_INVALID_SURFACE; return -1; }
    VAImage img; void *p = NULL;
    st = vaDeriveImage(dpy, c->zero, &img);
    if (st != VA_STATUS_SUCCESS) {
        /* only VA_STATUS_ERROR_OPERATION_FAILED sends Chromium to vaCreateImage + vaPutImage; anything else ends the upload */
        FAIL("vaDeriveImage of the clear surface: %s%s", vaErrorStr(st), st == VA_STATUS_ERROR_OPERATION_FAILED ? " (Chromium would fall back to vaPutImage)" : " (Chromium gives up here)");
        return -1;
    }
    if (img.format.fourcc != VA_FOURCC_NV12) { FAIL("the clear surface's image is fourcc 0x%x: Chromium takes NV12 only", img.format.fourcc); vaDestroyImage(dpy, img.image_id); return -1; }
    st = vaMapBuffer(dpy, img.buf, &p);
    if (st != VA_STATUS_SUCCESS || !p) { FAIL("vaMapBuffer of the clear surface's image: %s", vaErrorStr(st)); vaDestroyImage(dpy, img.image_id); return -1; }
    for (int y = 0; y < 16; y++) memset((uint8_t *)p + img.offsets[0] + (size_t)y * img.pitches[0], 0, 16);   /* libyuv::I420ToNV12 */
    for (int y = 0; y < 8; y++)  memset((uint8_t *)p + img.offsets[1] + (size_t)y * img.pitches[1], 0, 16);
    vaUnmapBuffer(dpy, img.buf);
    vaDestroyImage(dpy, img.image_id);
    st = vaSyncSurface(dpy, c->zero);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaSyncSurface of the clear surface: %s", vaErrorStr(st)); return -1; }
    return 0;
}
/* VaapiWrapper::BlitSurface, field for field (a driver that is not an old Intel one gets VA_FILTER_SCALING_DEFAULT),
   then the vaSyncSurface ClearVASurfaceWithVpp ends with.  Returns the first failing status. */
static VAStatus cr_blit(Cr *c, VASurfaceID src, int sw, int sh, VASurfaceID dst, int dw, int dh) {
    VAStatus st;
    if (c->buf == VA_INVALID_ID) {
        st = vaCreateBuffer(dpy, c->ctx, VAProcPipelineParameterBufferType, sizeof(VAProcPipelineParameterBuffer), 1, NULL, &c->buf);
        if (st != VA_STATUS_SUCCESS) { c->buf = VA_INVALID_ID; return st; }
    }
    VARectangle in, out;                                  /* on the stack: the buffer keeps pointers to them */
    void *m = NULL;
    st = vaMapBuffer(dpy, c->buf, &m);
    if (st != VA_STATUS_SUCCESS || !m) return st != VA_STATUS_SUCCESS ? st : VA_STATUS_ERROR_OPERATION_FAILED;
    VAProcPipelineParameterBuffer *p = m;
    memset(p, 0, sizeof *p);
    in = (VARectangle){ 0, 0, (uint16_t)sw, (uint16_t)sh };
    p->surface_region = &in;
    p->surface = src;
    p->surface_color_standard = VAProcColorStandardNone;
    out = (VARectangle){ 0, 0, (uint16_t)dw, (uint16_t)dh };
    p->output_region = &out;
    p->output_background_color = 0xff000000;
    p->output_color_standard = VAProcColorStandardNone;
    p->filter_flags = VA_FILTER_SCALING_DEFAULT;
    p->rotation_state = VA_ROTATION_NONE;
    vaUnmapBuffer(dpy, c->buf);
    if ((st = vaBeginPicture(dpy, c->ctx, dst)) != VA_STATUS_SUCCESS) return st;
    if ((st = vaRenderPicture(dpy, c->ctx, &c->buf, 1)) != VA_STATUS_SUCCESS) return st;
    if ((st = vaEndPicture(dpy, c->ctx)) != VA_STATUS_SUCCESS) return st;
    return vaSyncSurface(dpy, dst);
}

/* ── stage: menu ───────────────────────────────────────────────────────────────────────────────── */
static bool profile_listed(VAProfile want) {
    int n = vaMaxNumProfiles(dpy);
    VAProfile *list = calloc((size_t)(n > 0 ? n : 1), sizeof *list);
    bool found = false;
    if (list && vaQueryConfigProfiles(dpy, list, &n) == VA_STATUS_SUCCESS)
        for (int i = 0; i < n; i++) if (list[i] == want) found = true;
    free(list);
    return found;
}

static int run_absent(void) {
    printf("== the entrypoint must not be offered here\n");
    VAEntrypoint ep[16]; int nep = 0; VAConfigID cfg = VA_INVALID_ID;
    if (profile_listed(VAProfileNone)) FAIL("VAProfileNone is listed");
    else OK("VAProfileNone is not listed");
    VAStatus st = vaQueryConfigEntrypoints(dpy, VAProfileNone, ep, &nep);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_PROFILE) OK("vaQueryConfigEntrypoints(VAProfileNone): unsupported profile");
    else FAIL("vaQueryConfigEntrypoints(VAProfileNone): %s, expected an unsupported profile", vaErrorStr(st));
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_PROFILE) OK("vaCreateConfig(VAProfileNone, VideoProc): unsupported profile");
    else { FAIL("vaCreateConfig(VAProfileNone, VideoProc): %s, expected an unsupported profile", vaErrorStr(st)); if (st == VA_STATUS_SUCCESS) vaDestroyConfig(dpy, cfg); }
    return 0;
}

static int run_menu(void) {
    printf("== menu\n");
    if (!profile_listed(VAProfileNone)) {
        FAIL("VAProfileNone is not listed: no video processing here (RKVA_VPP=1 offers it to every client; unset, only to Chromium)");
        return -1;
    }
    OK("VAProfileNone is listed");
    VAEntrypoint ep[16]; int nep = 0;
    VAStatus st = vaQueryConfigEntrypoints(dpy, VAProfileNone, ep, &nep);
    if (st == VA_STATUS_SUCCESS && nep == 1 && ep[0] == VAEntrypointVideoProc) OK("its one entrypoint is VideoProc");
    else { FAIL("vaQueryConfigEntrypoints(VAProfileNone): %s, %d entrypoints, first %d", vaErrorStr(st), nep, nep ? (int)ep[0] : -1); return -1; }

    VAConfigAttrib at[2] = { { .type = VAConfigAttribRTFormat }, { .type = VAConfigAttribDecSliceMode } };
    st = vaGetConfigAttributes(dpy, VAProfileNone, VAEntrypointVideoProc, at, 2);
    unsigned rt = VA_RT_FORMAT_YUV420 | (hide10 ? 0 : VA_RT_FORMAT_YUV420_10);
    if (st == VA_STATUS_SUCCESS && at[0].value == rt) OK("RT formats 0x%x", at[0].value);
    else FAIL("vaGetConfigAttributes: %s, RT formats 0x%x, expected 0x%x", vaErrorStr(st), at[0].value, rt);
    if (at[1].value == VA_ATTRIB_NOT_SUPPORTED) OK("no slice mode: this entrypoint decodes nothing");
    else FAIL("VAConfigAttribDecSliceMode is 0x%x for VideoProc, expected not supported", at[1].value);

    /* the probe's config (VASupportedProfiles::FillProfileInfo_Locked): the RT format as the one attribute */
    VAConfigAttrib req = { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 };
    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, &req, 1, &cfg);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateConfig with RT format YUV420: %s", vaErrorStr(st)); return -1; }
    unsigned na = 0;
    st = vaQuerySurfaceAttributes(dpy, cfg, NULL, &na);
    VASurfaceAttrib *sa = st == VA_STATUS_SUCCESS && na ? calloc(na, sizeof *sa) : NULL;
    if (sa) st = vaQuerySurfaceAttributes(dpy, cfg, sa, &na);
    int maxw = 0, maxh = 0; bool nv12 = false, p010 = false;
    for (unsigned i = 0; sa && st == VA_STATUS_SUCCESS && i < na; i++) {
        if (sa[i].type == VASurfaceAttribMaxWidth)  maxw = sa[i].value.value.i;
        if (sa[i].type == VASurfaceAttribMaxHeight) maxh = sa[i].value.value.i;
        if (sa[i].type == VASurfaceAttribPixelFormat && (uint32_t)sa[i].value.value.i == VA_FOURCC_NV12) nv12 = true;
        if (sa[i].type == VASurfaceAttribPixelFormat && (uint32_t)sa[i].value.value.i == VA_FOURCC_P010) p010 = true;
    }
    free(sa);
    if (st == VA_STATUS_SUCCESS && maxw >= 3840 && maxh >= 2160 && nv12 && p010 == !hide10)
        OK("surface attributes: up to %dx%d, NV12%s", maxw, maxh, p010 ? " and P010" : "");
    else FAIL("vaQuerySurfaceAttributes: %s, max %dx%d, NV12 %d, P010 %d (Chromium drops a profile without a maximum size)", vaErrorStr(st), maxw, maxh, nv12, p010);
    vaDestroyConfig(dpy, cfg);

    /* the wrapper's config (VaapiWrapper::Initialize): no attributes; then vaQueryConfigAttributes the way Chromium
       calls it, with a count it never initialised */
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateConfig without attributes: %s", vaErrorStr(st)); return -1; }
    int amax = vaMaxNumConfigAttributes(dpy), nat = -12345;
    VAConfigAttrib *qa = calloc((size_t)(amax > 0 ? amax : 1), sizeof *qa);
    VAProfile qp = VAProfileH264Main; VAEntrypoint qe = VAEntrypointVLD;
    st = qa ? vaQueryConfigAttributes(dpy, cfg, &qp, &qe, qa, &nat) : VA_STATUS_ERROR_ALLOCATION_FAILED;
    bool have_rt = false;
    for (int i = 0; qa && st == VA_STATUS_SUCCESS && i < nat && i < amax; i++)
        if (qa[i].type == VAConfigAttribRTFormat && (qa[i].value & VA_RT_FORMAT_YUV420)) have_rt = true;
    if (st == VA_STATUS_SUCCESS && qp == VAProfileNone && qe == VAEntrypointVideoProc && have_rt) OK("vaQueryConfigAttributes names the profile, the entrypoint and the RT format");
    else FAIL("vaQueryConfigAttributes: %s, profile %d, entrypoint %d, %d attributes, RT format %s", vaErrorStr(st), (int)qp, (int)qe, nat, have_rt ? "there" : "missing");
    free(qa);
    vaDestroyConfig(dpy, cfg);

    /* pairs that do not exist */
    VAConfigID bad = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVLD, NULL, 0, &bad);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT) OK("VAProfileNone with the decode entrypoint is refused");
    else { FAIL("vaCreateConfig(VAProfileNone, VLD): %s, expected an unsupported entrypoint", vaErrorStr(st)); if (st == VA_STATUS_SUCCESS) vaDestroyConfig(dpy, bad); }
    st = vaCreateConfig(dpy, VAProfileH264Main, VAEntrypointVideoProc, NULL, 0, &bad);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT) OK("a codec profile with VideoProc is refused");
    else { FAIL("vaCreateConfig(H264Main, VideoProc): %s, expected an unsupported entrypoint", vaErrorStr(st)); if (st == VA_STATUS_SUCCESS) vaDestroyConfig(dpy, bad); }
    VAConfigAttrib rgb = { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_RGB32 };
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, &rgb, 1, &bad);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT) OK("an RGB config is refused");
    else { FAIL("vaCreateConfig with RT format RGB32: %s, expected an unsupported RT format", vaErrorStr(st)); if (st == VA_STATUS_SUCCESS) vaDestroyConfig(dpy, bad); }
    return 0;
}

/* ── stages: clear and re-import (Chromium's two paths) ────────────────────────────────────────── */
#define POOL 3
static void run_clear(Cr *c, int w, int h, bool ten) {
    printf("== clear: %d surfaces %dx%d %s, allocated, exported and cleared as Chromium 160 does; then imported again and cleared\n", POOL, w, h, ten ? "P010" : "NV12");
    Frame f[POOL];
    Want  zero = { .n = 1, .sr = { { 0, 0, 16, 16 } }, .dr = { { 0, 0, w, h } }, .zero = true };
    int   got = 0, good = 0;
    long long us = 0, worst = 0;
    for (int i = 0; i < POOL; i++) { f[i].fd = -1; f[i].sid = VA_INVALID_SURFACE; f[i].pic.p = NULL; }
    for (; got < POOL; got++) if (frame_make(w, h, ten, &f[got])) break;
    if (got < POOL) goto out;
    for (int i = 0; i < POOL; i++) {
        frame_fill(&f[i]);
        long long t0 = now_us();
        VAStatus st = cr_blit(c, c->zero, 16, 16, f[i].sid, w, h);
        long long t = now_us() - t0;
        us += t; if (t > worst) worst = t;
        if (st != VA_STATUS_SUCCESS) { FAIL("the clear of surface %d failed: %s (Chromium: \"Failed to clear VASurface with VPP\")", i, vaErrorStr(st)); continue; }
        cpu_access(f[i].fd, true, false);
        good += check_pic(&f[i].pic, &zero, "export path") == 0;
        cpu_access(f[i].fd, false, false);
    }
    if (good == POOL) OK("export path: the %d pictures are zero and nothing else in their buffers changed (pitch %u, %u rows; %lld us a clear, longest %lld)",
                         POOL, f[0].pic.pitch, f[0].pic.uv / f[0].pic.pitch, us / POOL, worst);
    else FAIL("export path: %d of %d surfaces hold a cleared picture in an otherwise untouched buffer", good, POOL);

    /* the decoder is re-created: its surfaces go, the pooled buffers stay and come back as imported surfaces */
    for (int i = 0; i < POOL; i++) { vaDestroySurfaces(dpy, &f[i].sid, 1); f[i].sid = VA_INVALID_SURFACE; }
    good = 0; us = 0; worst = 0;
    for (int i = 0; i < POOL; i++) {
        frame_fill(&f[i]);
        VAStatus st = frame_import(&f[i]);
        if (st != VA_STATUS_SUCCESS) { f[i].sid = VA_INVALID_SURFACE; FAIL("vaCreateSurfaces(DRM_PRIME) over pooled buffer %d: %s", i, vaErrorStr(st)); continue; }
        long long t0 = now_us();
        st = cr_blit(c, c->zero, 16, 16, f[i].sid, w, h);
        long long t = now_us() - t0;
        us += t; if (t > worst) worst = t;
        if (st != VA_STATUS_SUCCESS) { FAIL("the clear of imported surface %d failed: %s", i, vaErrorStr(st)); continue; }
        cpu_access(f[i].fd, true, false);
        good += check_pic(&f[i].pic, &zero, "import path") == 0;
        cpu_access(f[i].fd, false, false);
    }
    if (good == POOL) OK("import path: the same, in the buffers the client kept (%lld us a clear, longest %lld)", us / POOL, worst);
    else FAIL("import path: %d of %d imported surfaces hold a cleared picture in an otherwise untouched buffer", good, POOL);
out:
    for (int i = 0; i < got; i++) frame_free(&f[i]);
}

/* ── general blits ─────────────────────────────────────────────────────────────────────────────── */
enum { BAD_NONE, BAD_FILTER, BAD_ROTATION, BAD_MIRROR, BAD_BLEND, BAD_ADD_OUT, BAD_STANDARD, BAD_RANGE };
typedef struct {
    VASurfaceID src;
    const Rect *sr, *dr;                 /* NULL = the whole picture */
    uint32_t    bg;
    int         bad;                     /* one thing the driver does not do */
} Blit;

/* One pipeline buffer, made with its contents as FFmpeg and GStreamer make it.  The rectangles and the extras it
   points to live in `keep` until the picture is ended. */
typedef struct { VARectangle in, out; VABufferID filter; VABlendState blend; VASurfaceID extra; } Keep;
static VAStatus blit_buffer(VAContextID ctx, const Blit *b, Keep *keep, VABufferID *id) {
    VAProcPipelineParameterBuffer p;
    memset(&p, 0, sizeof p);
    memset(keep, 0, sizeof *keep); keep->filter = VA_INVALID_ID;
    p.surface = b->src;
    if (b->sr) { keep->in  = (VARectangle){ (int16_t)b->sr->x, (int16_t)b->sr->y, (uint16_t)b->sr->w, (uint16_t)b->sr->h }; p.surface_region = &keep->in; }
    if (b->dr) { keep->out = (VARectangle){ (int16_t)b->dr->x, (int16_t)b->dr->y, (uint16_t)b->dr->w, (uint16_t)b->dr->h }; p.output_region = &keep->out; }
    p.output_background_color = b->bg;
    switch (b->bad) {
    case BAD_FILTER: {
        VAProcFilterParameterBufferDeinterlacing di = { .type = VAProcFilterDeinterlacing, .algorithm = VAProcDeinterlacingBob };
        if (vaCreateBuffer(dpy, ctx, VAProcFilterParameterBufferType, sizeof di, 1, &di, &keep->filter) != VA_STATUS_SUCCESS) keep->filter = VA_INVALID_ID;
        p.filters = &keep->filter; p.num_filters = 1;
        break; }
    case BAD_ROTATION: p.rotation_state = VA_ROTATION_90; break;
    case BAD_MIRROR:   p.mirror_state = VA_MIRROR_HORIZONTAL; break;
    case BAD_BLEND:    keep->blend = (VABlendState){ .flags = VA_BLEND_GLOBAL_ALPHA, .global_alpha = 0.5f }; p.blend_state = &keep->blend; break;
    case BAD_ADD_OUT:  keep->extra = b->src; p.additional_outputs = &keep->extra; p.num_additional_outputs = 1; break;
    case BAD_STANDARD: p.surface_color_standard = VAProcColorStandardBT601; p.output_color_standard = VAProcColorStandardBT709; break;
    case BAD_RANGE:    p.input_color_properties.color_range = VA_SOURCE_RANGE_FULL; p.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED; break;
    default: break;
    }
    return vaCreateBuffer(dpy, ctx, VAProcPipelineParameterBufferType, sizeof p, 1, &p, id);
}
/* vaBeginPicture, one vaRenderPicture per blit, vaEndPicture; the status of the first call that fails (a client
   stops there, as Chromium does: no vaEndPicture after a refused vaRenderPicture). */
static VAStatus blit_run(VAContextID ctx, VASurfaceID dst, const Blit *b, int n) {
    Keep keep[2]; VABufferID id[2] = { VA_INVALID_ID, VA_INVALID_ID };
    VAStatus st = VA_STATUS_SUCCESS;
    for (int i = 0; i < n && st == VA_STATUS_SUCCESS; i++) st = blit_buffer(ctx, &b[i], &keep[i], &id[i]);
    if (st == VA_STATUS_SUCCESS) st = vaBeginPicture(dpy, ctx, dst);
    for (int i = 0; i < n && st == VA_STATUS_SUCCESS; i++) st = vaRenderPicture(dpy, ctx, &id[i], 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy, ctx);
    for (int i = 0; i < n; i++) {
        if (id[i] != VA_INVALID_ID) vaDestroyBuffer(dpy, id[i]);
        if (i < n && keep[i].filter != VA_INVALID_ID && b[i].bad == BAD_FILTER) vaDestroyBuffer(dpy, keep[i].filter);
    }
    return st;
}

/* an opaque background colour and its Y'CbCr, BT.601 limited range (the driver's choice for a picture of SD height
   whose pipeline names no colour standard) */
#define BG_ARGB 0xffc04020u
static void bg601(uint32_t argb, int *y, int *cb, int *cr) {
    double r = (argb >> 16 & 0xff) / 255.0, g = (argb >> 8 & 0xff) / 255.0, b = (argb & 0xff) / 255.0;
    double yy = 0.299 * r + 0.587 * g + 0.114 * b;
    *y  = (int)(16.0 + 219.0 * yy + 0.5);
    *cb = (int)(128.0 + 224.0 * (b - yy) / 1.772 + 0.5);
    *cr = (int)(128.0 + 224.0 * (r - yy) / 1.402 + 0.5);
}

static void run_blits(Cr *c) {
    printf("== blits: a 64x48 pattern into targets of both depths\n");
    static const Rect part_s = { 8, 4, 32, 24 }, part_d = { 20, 10, 50, 38 }, odd_s = { 3, 5, 21, 17 }, odd_d = { 7, 9, 33, 41 };
    static const Rect left = { 0, 0, 64, 96 }, right = { 64, 0, 64, 96 }, whole_s = { 0, 0, 64, 48 };
    int by, bcb, bcr;
    bg601(BG_ARGB, &by, &bcb, &bcr);
    for (int sten = 0; sten < (hide10 ? 1 : 2); sten++) {
        Surf src;
        if (surf_make(64, 48, sten, &src)) return;
        memset(src.pic.p, SENTINEL, src.pic.size);
        pattern(&src.pic);
        for (int dten = 0; dten < (hide10 ? 1 : 2); dten++) {
            const char *pair = sten ? (dten ? "P010 to P010" : "P010 to NV12") : (dten ? "NV12 to P010" : "NV12 to NV12");
            int before = failures;
            struct { const char *what; int w, h; int n; Blit b[2]; Want want; } cs[] = {
                { "a copy at one size, no regions given", 64, 48, 1, { { src.sid, NULL, NULL, 0xff000000, 0 } },
                  { .n = 1, .sr = { whole_s }, .dr = { { 0, 0, 64, 48 } } } },
                { "twice the size", 128, 96, 1, { { src.sid, NULL, NULL, 0xff000000, 0 } },
                  { .n = 1, .sr = { whole_s }, .dr = { { 0, 0, 128, 96 } } } },
                { "scaled down to 40x30", 40, 30, 1, { { src.sid, NULL, NULL, 0xff000000, 0 } },
                  { .n = 1, .sr = { whole_s }, .dr = { { 0, 0, 40, 30 } } } },
                { "a part into a part, opaque background", 128, 96, 1, { { src.sid, &part_s, &part_d, BG_ARGB, 0 } },
                  { .n = 1, .sr = { part_s }, .dr = { part_d }, .bg = true, .by = by, .bcb = bcb, .bcr = bcr } },
                { "a part into a part, transparent background", 128, 96, 1, { { src.sid, &part_s, &part_d, 0x00c04020, 0 } },
                  { .n = 1, .sr = { part_s }, .dr = { part_d } } },
                { "odd origins and sizes, opaque background", 101, 77, 1, { { src.sid, &odd_s, &odd_d, BG_ARGB, 0 } },
                  { .n = 1, .sr = { odd_s }, .dr = { odd_d }, .bg = true, .by = by, .bcb = bcb, .bcr = bcr } },
                { "two blits into one picture: the second must not paint the background again", 128, 96, 2,
                  { { src.sid, NULL, &left, BG_ARGB, 0 }, { src.sid, &part_s, &right, BG_ARGB, 0 } },
                  { .n = 2, .sr = { whole_s, part_s }, .dr = { left, right }, .bg = true, .by = by, .bcb = bcb, .bcr = bcr } },
            };
            for (unsigned i = 0; i < sizeof cs / sizeof cs[0]; i++) {
                Surf dst;
                if (surf_make(cs[i].w, cs[i].h, dten, &dst)) continue;
                memset(dst.pic.p, SENTINEL, dst.pic.size);
                cs[i].want.sten = sten;
                VAStatus st = blit_run(c->ctx, dst.sid, cs[i].b, cs[i].n);
                if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, dst.sid);
                if (st != VA_STATUS_SUCCESS) FAIL("%s, %s: %s", pair, cs[i].what, vaErrorStr(st));
                else {
                    char what[160]; snprintf(what, sizeof what, "%s, %s", pair, cs[i].what);
                    check_pic(&dst.pic, &cs[i].want, what);
                }
                surf_free(&dst);
            }
            if (failures == before) OK("%s: %u cases, every sample of every target buffer as expected", pair, (unsigned)(sizeof cs / sizeof cs[0]));
        }
        /* the source is unchanged by all of it */
        Want same = { .n = 1, .sr = { whole_s }, .dr = { whole_s }, .sten = sten };
        if (check_pic(&src.pic, &same, "the source after the blits") == 0) OK("the %s source is unchanged", sten ? "P010" : "NV12");
        surf_free(&src);
    }
    if (hide10) note_not_run("P010 blits (RKVA_HIDE_10BIT is set)");
}

/* ── stage: refusals ───────────────────────────────────────────────────────────────────────────── */
static uint64_t fnv(const uint8_t *p, size_t n) { uint64_t h = 0xcbf29ce484222325ULL; while (n--) { h ^= *p++; h *= 0x100000001b3ULL; } return h; }

static void run_refusals(Cr *c) {
    printf("== refusals: what the driver does not do must fail and leave the target alone\n");
    Surf src, dst;
    if (surf_make(64, 48, false, &src)) return;
    if (surf_make(128, 96, false, &dst)) { surf_free(&src); return; }
    pattern(&src.pic);
    memset(dst.pic.p, SENTINEL, dst.pic.size);
    uint64_t clean = fnv(dst.pic.p, dst.pic.size);
    static const Rect out_of = { 40, 30, 32, 24 }, negative = { -4, 0, 32, 24 }, empty = { 0, 0, 0, 24 }, too_big = { 100, 80, 40, 30 };
    struct { const char *what; Blit b; VAStatus want; } cs[] = {
        { "a filter",                               { src.sid, NULL, NULL, 0xff000000, BAD_FILTER },   VA_STATUS_ERROR_UNSUPPORTED_FILTER },
        { "rotation",                               { src.sid, NULL, NULL, 0xff000000, BAD_ROTATION }, VA_STATUS_ERROR_UNIMPLEMENTED },
        { "mirroring",                              { src.sid, NULL, NULL, 0xff000000, BAD_MIRROR },   VA_STATUS_ERROR_UNIMPLEMENTED },
        { "blending",                               { src.sid, NULL, NULL, 0xff000000, BAD_BLEND },    VA_STATUS_ERROR_UNIMPLEMENTED },
        { "an additional output",                   { src.sid, NULL, NULL, 0xff000000, BAD_ADD_OUT },  VA_STATUS_ERROR_UNIMPLEMENTED },
        { "BT.601 in, BT.709 out",                  { src.sid, NULL, NULL, 0xff000000, BAD_STANDARD }, VA_STATUS_ERROR_UNIMPLEMENTED },
        { "full range in, limited range out",       { src.sid, NULL, NULL, 0xff000000, BAD_RANGE },    VA_STATUS_ERROR_UNIMPLEMENTED },
        { "a source region that leaves the picture", { src.sid, &out_of, NULL, 0xff000000, 0 },         VA_STATUS_ERROR_INVALID_PARAMETER },
        { "a source region with a negative origin", { src.sid, &negative, NULL, 0xff000000, 0 },       VA_STATUS_ERROR_INVALID_PARAMETER },
        { "an empty source region",                 { src.sid, &empty, NULL, 0xff000000, 0 },          VA_STATUS_ERROR_INVALID_PARAMETER },
        { "an output region that leaves the picture", { src.sid, NULL, &too_big, 0xff000000, 0 },       VA_STATUS_ERROR_INVALID_PARAMETER },
        { "the target as its own source",           { dst.sid, NULL, NULL, 0xff000000, 0 },            VA_STATUS_ERROR_INVALID_PARAMETER },
        { "a source that is no surface",            { 0x03ffff00, NULL, NULL, 0xff000000, 0 },         VA_STATUS_ERROR_INVALID_SURFACE },
    };
    int good = 0, n = (int)(sizeof cs / sizeof cs[0]);
    for (int i = 0; i < n; i++) {
        VAStatus st = blit_run(c->ctx, dst.sid, &cs[i].b, 1);
        bool same = fnv(dst.pic.p, dst.pic.size) == clean;
        if (st == cs[i].want && same) good++;
        else FAIL("%s: %s%s, expected %s and an untouched target", cs[i].what, st == VA_STATUS_SUCCESS ? "accepted" : vaErrorStr(st), same ? "" : ", target written", vaErrorStr(cs[i].want));
        if (!same) memset(dst.pic.p, SENTINEL, dst.pic.size);
    }
    if (good == n) OK("%d requests refused, each with its status, the target untouched", n);

    /* Calls out of order and objects of the wrong kind, on a context of its own: each refused request above left its
       picture open (a client that stops at a refused vaRenderPicture never calls vaEndPicture, Chromium included). */
    Blit ok = { src.sid, NULL, NULL, 0xff000000, 0 };
    Cr c2; Keep keep; VABufferID id = VA_INVALID_ID;
    VAStatus st = cr_open(&c2) ? VA_STATUS_ERROR_OPERATION_FAILED : blit_buffer(c2.ctx, &ok, &keep, &id);
    if (st != VA_STATUS_SUCCESS) FAIL("a second context and a pipeline buffer for it: %s", vaErrorStr(st));
    else {
        st = vaRenderPicture(dpy, c2.ctx, &id, 1);
        if (st != VA_STATUS_SUCCESS && fnv(dst.pic.p, dst.pic.size) == clean) OK("vaRenderPicture without vaBeginPicture is refused (%s)", vaErrorStr(st));
        else FAIL("vaRenderPicture without vaBeginPicture: %s", st == VA_STATUS_SUCCESS ? "accepted" : "refused, but the target was written");
        st = vaEndPicture(dpy, c2.ctx);
        if (st != VA_STATUS_SUCCESS) OK("vaEndPicture without vaBeginPicture is refused (%s)", vaErrorStr(st));
        else FAIL("vaEndPicture without vaBeginPicture: accepted");
        st = vaBeginPicture(dpy, c2.ctx, 0x03ffff00);
        if (st == VA_STATUS_ERROR_INVALID_SURFACE) OK("vaBeginPicture on a target that is no surface is refused");
        else FAIL("vaBeginPicture on a target that is no surface: %s, expected an invalid surface", vaErrorStr(st));
        /* a whole picture, and then one more vaRenderPicture: the picture ended with vaEndPicture */
        st = blit_run(c2.ctx, dst.sid, &ok, 1);
        memset(dst.pic.p, SENTINEL, dst.pic.size);
        if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, c2.ctx, &id, 1);
        if (st != VA_STATUS_SUCCESS && fnv(dst.pic.p, dst.pic.size) == clean) OK("vaRenderPicture after vaEndPicture is refused (%s)", vaErrorStr(st));
        else FAIL("vaRenderPicture after vaEndPicture: %s", st == VA_STATUS_SUCCESS ? "accepted" : "refused, but the target was written");
        /* a buffer of another type in a picture */
        uint8_t junk[64] = { 0 }; VABufferID other = VA_INVALID_ID;
        st = vaCreateBuffer(dpy, c2.ctx, VAPictureParameterBufferType, sizeof junk, 1, junk, &other);
        if (st == VA_STATUS_SUCCESS) {
            st = vaBeginPicture(dpy, c2.ctx, dst.sid);
            if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, c2.ctx, &other, 1);
            if (st == VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE && fnv(dst.pic.p, dst.pic.size) == clean) OK("a buffer that is no pipeline is refused");
            else FAIL("a picture parameter buffer rendered into a video processing context: %s%s, expected an unsupported buffer type and an untouched target",
                      vaErrorStr(st), fnv(dst.pic.p, dst.pic.size) == clean ? "" : ", target written");
            vaDestroyBuffer(dpy, other);
        }
        vaDestroyBuffer(dpy, id);
    }
    cr_close(&c2);
    memset(dst.pic.p, SENTINEL, dst.pic.size);
    st = blit_run(c->ctx, dst.sid, &ok, 1);
    Want w = { .n = 1, .sr = { { 0, 0, 64, 48 } }, .dr = { { 0, 0, 128, 96 } } };
    if (st == VA_STATUS_SUCCESS && check_pic(&dst.pic, &w, "the blit after the refusals") == 0) OK("after all of them the context still works");
    else if (st != VA_STATUS_SUCCESS) FAIL("the blit after the refusals: %s", vaErrorStr(st));
    surf_free(&dst); surf_free(&src);
}

/* ── stage: queries ────────────────────────────────────────────────────────────────────────────── */
static void run_queries(Cr *c) {
    printf("== queries\n");
    VAProcFilterType ft[VAProcFilterCount]; unsigned nf = VAProcFilterCount;
    VAStatus st = vaQueryVideoProcFilters(dpy, c->ctx, ft, &nf);
    if (st == VA_STATUS_SUCCESS && nf == 0) OK("vaQueryVideoProcFilters: no filters");
    else FAIL("vaQueryVideoProcFilters: %s, %u filters, expected success and none", vaErrorStr(st), nf);
    VAProcFilterCapDeinterlacing dc[VAProcDeinterlacingCount]; unsigned ndc = VAProcDeinterlacingCount;
    st = vaQueryVideoProcFilterCaps(dpy, c->ctx, VAProcFilterDeinterlacing, dc, &ndc);
    if (st != VA_STATUS_SUCCESS) OK("vaQueryVideoProcFilterCaps(deinterlacing) is refused (%s)", vaErrorStr(st));
    else FAIL("vaQueryVideoProcFilterCaps(deinterlacing): success with %u algorithms; there is no deinterlacer", ndc);

    /* the documented call: the driver sets the list pointers */
    VAProcPipelineCaps caps;
    memset(&caps, 0x55, sizeof caps);
    caps.input_color_standards = NULL;  caps.num_input_color_standards = VAProcColorStandardCount;
    caps.output_color_standards = NULL; caps.num_output_color_standards = VAProcColorStandardCount;
    st = vaQueryVideoProcPipelineCaps(dpy, c->ctx, NULL, 0, &caps);
    bool in_nv12 = false, in_p010 = false, out_nv12 = false, out_p010 = false;
    if (st == VA_STATUS_SUCCESS) {
        for (uint32_t i = 0; caps.input_pixel_format && i < caps.num_input_pixel_formats && i < 16; i++) {
            if (caps.input_pixel_format[i] == VA_FOURCC_NV12) in_nv12 = true;
            if (caps.input_pixel_format[i] == VA_FOURCC_P010) in_p010 = true;
        }
        for (uint32_t i = 0; caps.output_pixel_format && i < caps.num_output_pixel_formats && i < 16; i++) {
            if (caps.output_pixel_format[i] == VA_FOURCC_NV12) out_nv12 = true;
            if (caps.output_pixel_format[i] == VA_FOURCC_P010) out_p010 = true;
        }
    }
    if (st != VA_STATUS_SUCCESS) FAIL("vaQueryVideoProcPipelineCaps: %s", vaErrorStr(st));
    else {
        if (in_nv12 && out_nv12 && in_p010 == !hide10 && out_p010 == !hide10) OK("pipeline: NV12%s in and out", hide10 ? "" : " and P010");
        else FAIL("pipeline formats: in NV12 %d P010 %d, out NV12 %d P010 %d", in_nv12, in_p010, out_nv12, out_p010);
        if (caps.max_input_width >= 3840 && caps.max_input_height >= 2160 && caps.max_output_width >= 3840 && caps.max_output_height >= 2160 &&
            caps.min_input_width <= 16 && caps.min_input_height <= 16 && caps.min_output_width <= 16 && caps.min_output_height <= 16)
            OK("pipeline sizes: %ux%u to %ux%u in, %ux%u to %ux%u out", caps.min_input_width, caps.min_input_height, caps.max_input_width, caps.max_input_height,
               caps.min_output_width, caps.min_output_height, caps.max_output_width, caps.max_output_height);
        else FAIL("pipeline sizes: in %ux%u..%ux%u, out %ux%u..%ux%u", caps.min_input_width, caps.min_input_height, caps.max_input_width, caps.max_input_height,
                  caps.min_output_width, caps.min_output_height, caps.max_output_width, caps.max_output_height);
        if (!(caps.rotation_flags & ~(1u << VA_ROTATION_NONE)) && !caps.mirror_flags && !caps.blend_flags && !caps.num_additional_outputs &&
            !caps.num_forward_references && !caps.num_backward_references)
            OK("pipeline: no rotation, mirroring, blending, additional outputs or reference frames claimed");
        else FAIL("pipeline claims rotation 0x%x, mirror 0x%x, blend 0x%x, %u additional outputs, %u+%u references: the driver does none of it",
                  caps.rotation_flags, caps.mirror_flags, caps.blend_flags, caps.num_additional_outputs, caps.num_forward_references, caps.num_backward_references);
        if (caps.input_color_standards && caps.output_color_standards && caps.num_input_color_standards <= VAProcColorStandardCount &&
            caps.num_output_color_standards <= VAProcColorStandardCount)
            OK("pipeline: %u input and %u output colour standards named", caps.num_input_color_standards, caps.num_output_color_standards);
        else FAIL("pipeline colour standards: lists %p / %p, counts %u / %u", (void *)caps.input_color_standards, (void *)caps.output_color_standards,
                  caps.num_input_color_standards, caps.num_output_color_standards);
    }
    /* with a filter in the pipeline: there is none to have */
    VAProcFilterParameterBufferDeinterlacing di = { .type = VAProcFilterDeinterlacing, .algorithm = VAProcDeinterlacingBob };
    VABufferID fb = VA_INVALID_ID;
    if (vaCreateBuffer(dpy, c->ctx, VAProcFilterParameterBufferType, sizeof di, 1, &di, &fb) == VA_STATUS_SUCCESS) {
        memset(&caps, 0, sizeof caps);
        st = vaQueryVideoProcPipelineCaps(dpy, c->ctx, &fb, 1, &caps);
        if (st != VA_STATUS_SUCCESS) OK("vaQueryVideoProcPipelineCaps with a filter is refused (%s)", vaErrorStr(st));
        else FAIL("vaQueryVideoProcPipelineCaps with a deinterlacing filter: success");
        vaDestroyBuffer(dpy, fb);
    }
}

/* ── stage: contexts ───────────────────────────────────────────────────────────────────────────── */
#define MANY 64
static void run_contexts(Cr *c) {
    printf("== contexts\n");
    VAContextID v[MANY]; int n = 0; VAStatus st = VA_STATUS_SUCCESS;
    for (; n < MANY; n++) if ((st = vaCreateContext(dpy, c->cfg, 0, 0, 0, NULL, 0, &v[n])) != VA_STATUS_SUCCESS) break;
    if (n >= 16 && n < MANY && st == VA_STATUS_ERROR_ALLOCATION_FAILED) OK("%d more video processing contexts at once, the next one refused cleanly (%s)", n, vaErrorStr(st));
    else if (n == MANY) OK("%d more video processing contexts at once", n);
    else FAIL("%d video processing contexts could be made, then: %s (Chromium keeps one for each of up to 8 decoders)", n, vaErrorStr(st));

    /* every decoder must still be available: a video processing context is no decoder */
    if (getenv("VA_VPP_NO_DECODERS")) note_not_run("eight decoders next to the video processing contexts (VA_VPP_NO_DECODERS is set)");
    else {
        VAConfigID dc = VA_INVALID_ID; VAContextID dctx[8]; int nd = 0;
        st = vaCreateConfig(dpy, VAProfileH264Main, VAEntrypointVLD, NULL, 0, &dc);
        if (st != VA_STATUS_SUCCESS) FAIL("vaCreateConfig(H264Main): %s", vaErrorStr(st));
        else {
            for (; nd < 8; nd++) if ((st = vaCreateContext(dpy, dc, 1920, 1080, VA_PROGRESSIVE, NULL, 0, &dctx[nd])) != VA_STATUS_SUCCESS) break;
            if (nd == 8) OK("eight H.264 decoders open next to %d video processing contexts", n + 1);
            else FAIL("only %d of 8 decoders could be opened next to %d video processing contexts: %s", nd, n + 1, vaErrorStr(st));
            for (int i = 0; i < nd; i++) vaDestroyContext(dpy, dctx[i]);
            vaDestroyConfig(dpy, dc);
        }
    }
    for (int i = 0; i < n; i++) {
        st = vaDestroyContext(dpy, v[i]);
        if (st != VA_STATUS_SUCCESS) { FAIL("vaDestroyContext of video processing context %d: %s", i, vaErrorStr(st)); break; }
    }
    VAContextID again = VA_INVALID_ID;
    st = vaCreateContext(dpy, c->cfg, 0, 0, 0, NULL, 0, &again);
    if (st == VA_STATUS_SUCCESS) { OK("after destroying them a new one can be made"); vaDestroyContext(dpy, again); }
    else FAIL("a video processing context after destroying %d: %s", n, vaErrorStr(st));
    st = vaDestroyContext(dpy, again);
    if (st != VA_STATUS_SUCCESS) OK("destroying a context twice is refused (%s)", vaErrorStr(st));
    else FAIL("destroying a video processing context twice: success");
}

/* ── stage: threads ────────────────────────────────────────────────────────────────────────────── */
typedef struct { VASurfaceID src; int id; long bad; } Job;
static void *thread_main(void *arg) {
    Job *j = arg;
    Cr c; Surf dst;
    if (cr_open(&c)) { j->bad = 1; return NULL; }
    if (surf_make(160, 120, (j->id & 1) && !hide10, &dst)) { cr_close(&c); j->bad = 1; return NULL; }
    for (int i = 0; i < 60 && !j->bad; i++) {
        Rect sr = { (i * 3 + j->id) % 16, (i * 5) % 12, 24 + (i * 7) % 24, 18 + (i * 11) % 18 };
        Rect dr = { (i * 13) % 40, (i * 17 + j->id * 3) % 30, 60 + (i * 19) % 60, 45 + (i * 23) % 45 };
        Blit b = { j->src, &sr, &dr, 0, 0 };
        Want w = { .n = 1, .sr = { sr }, .dr = { dr } };
        memset(dst.pic.p, SENTINEL, dst.pic.size);
        VAStatus st = blit_run(c.ctx, dst.sid, &b, 1);
        if (st != VA_STATUS_SUCCESS) { FAIL("thread %d, blit %d: %s", j->id, i, vaErrorStr(st)); j->bad++; }
        else j->bad += check_pic(&dst.pic, &w, j->id ? "thread 1" : "thread 0");
    }
    surf_free(&dst);
    cr_close(&c);
    return NULL;
}
static void run_threads(void) {
    printf("== threads: two contexts on two threads, one source\n");
    Surf src;
    if (surf_make(64, 48, false, &src)) return;
    pattern(&src.pic);
    Job job[2] = { { src.sid, 0, 0 }, { src.sid, 1, 0 } };
    pthread_t t[2];
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, thread_main, &job[i]);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    if (!job[0].bad && !job[1].bad) OK("60 blits on each thread, every target as expected");
    surf_free(&src);
    if (hide10) note_not_run("a P010 target on the second thread (RKVA_HIDE_10BIT is set)");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool expect_absent = false, menu_only = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--expect-absent")) expect_absent = true;
        else if (!strcmp(argv[i], "--menu-only")) menu_only = true;
        else if (!strcmp(argv[i], "--type=gpu-process")) ;          /* for the driver to read in /proc/self/cmdline */
        else { printf("usage: %s [--menu-only] [--expect-absent] [--type=gpu-process]\n", argv[0]); return SKIP; }
    }
    hide10 = getenv("RKVA_HIDE_10BIT") != NULL;

    const char *nodes[] = { getenv("VA_DRM_NODE"), "/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/renderD130", "/dev/dri/renderD131", "/dev/dri/card0" };
    int fd = -1, maj, min;
    for (unsigned i = 0; i < sizeof nodes / sizeof nodes[0] && !dpy; i++) {
        if (!nodes[i] || !*nodes[i]) continue;
        fd = open(nodes[i], O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        dpy = vaGetDisplayDRM(fd);
        if (dpy && vaInitialize(dpy, &maj, &min) == VA_STATUS_SUCCESS) { printf("VA %d.%d on %s: %s\n", maj, min, nodes[i], vaQueryVendorString(dpy)); break; }
        dpy = NULL; close(fd); fd = -1;
    }
    if (!dpy) { printf("no VA display\n"); return SKIP; }
    int fds0 = nfds();

    if (expect_absent) run_absent();
    else if (run_menu() == 0) {
        Cr c;
        if (cr_open(&c) == 0) {
            if (cr_zero_surface(&c) == 0) {
                OK("the 16x16 clear surface: made, written through vaDeriveImage (NV12) and synced");
                if (menu_only) run_clear(&c, 1920, 1080, false);
                else {
                    static const struct { int w, h; } size[] = { { 1920, 1080 }, { 3840, 2160 }, { 854, 480 }, { 2970, 2160 }, { 16, 16 } };
                    for (unsigned i = 0; i < sizeof size / sizeof size[0]; i++)
                        for (int ten = 0; ten < (hide10 ? 1 : 2); ten++) run_clear(&c, size[i].w, size[i].h, ten);
                    if (hide10) note_not_run("P010 clears (RKVA_HIDE_10BIT is set)");
                    run_blits(&c);
                    run_refusals(&c);
                    run_queries(&c);
                    run_contexts(&c);
                    run_threads();
                }
            }
            cr_close(&c);
        }
        if (menu_only) note_not_run("every stage after the first clear (--menu-only)");
    }

    int fds1 = nfds();
    if (fds0 >= 0 && fds1 == fds0) OK("open file descriptors: %d before, %d after", fds0, fds1);
    else if (fds0 >= 0) FAIL("open file descriptors: %d before, %d after", fds0, fds1);
    vaTerminate(dpy); close(fd);
    printf("%s: %d failure%s%s%s%s\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s",
           not_run[0] ? " (not run: " : "", not_run, not_run[0] ? ")" : "");
    return failures ? 1 : 0;
}
