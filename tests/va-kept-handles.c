/* va-kept-handles — does a client that KEEPS the handles vaExportSurfaceHandle gave it see each surface's current
 * picture through them, and does a client that takes a new handle for every picture still get zero-copy?
 * (KI-26; the zero-copy evidence in src/rockchip_drv_video.c)
 *
 * An exported handle is a handle to the surface.  mpv's vo_dmabuf_wayland relies on that: it makes one wl_buffer per
 * VASurfaceID, calls vaExportSurfaceHandle only until it holds 15 of them, shows every later picture of a surface
 * through the wl_buffer it has, and starts over at a seek or when the VO is reconfigured.  It never calls
 * vaSyncSurface.  Up to 5.0.0 the driver switched to exporting MPP's own buffer of each picture (8-bit zero-copy) as
 * soon as one surface was exported again after a new decode, which those first 15 pictures do; the handles kept from
 * then on showed whatever MPP decoded into those buffers next.  The driver now takes a client for one that wants a
 * new handle per picture only on evidence: pictures both exported and synced by the client, enough of them in a row.
 *
 * Stages, each with a decoder and surfaces of its own, the clip decoded over and over (its first frame must be a
 * key frame).  "MPP's buffer" = an export that is not the surface's own buffer, i.e. zero-copy.
 *   kept       the vo_dmabuf_wayland pattern over 4 surfaces, 240 pictures, handles forgotten every 60 ("seek"), no
 *              vaSyncSurface: every picture read through its handle, kept or new, must be the picture just decoded
 *              into the surface, and no handle may be MPP's buffer
 *   reconfig   the same client forgetting its handles several times in quick succession with nothing dropped (mpv:
 *              the VO is reconfigured, e.g. the aspect key pressed a few times), then playing on; a sweep of the
 *              distance between the resets.  Same two demands.  (A first version of the fix counted exported
 *              pictures only and failed this.)
 *   kept+sync  a client that keeps handles and DOES sync the pictures it exports (none is known), with a seek every
 *              40 pictures that leaves one decoded picture unshown, as mpv's seeks do: same two demands.  This is
 *              what the count of pictures in a row is for
 *   kept, all synced   the same, but it syncs every picture it shows, kept handle or new, as va.h asks; a seek
 *              every 60 pictures.  Same two demands: a sync without an export must not count
 *   shot       the vo_dmabuf_wayland pattern again (it never syncs), with somebody else reading every picture it
 *              shows through vaSyncSurface + vaDeriveImage: mpv's "screenshot each-frame", which is FFmpeg's
 *              download.  With reconfigurations (nothing dropped) and with seeks.  Same two demands: that sync is
 *              not the VO's, and a picture read through an image was not taken through a handle
 *   export     export, then vaSyncSurface, for every picture (Firefox, mpv vo=gpu/gpu-next), 120 pictures: all
 *              right, and no MPP buffer within the first 16
 *   isolated   the same decoder: one picture decoded and never shown, then 40 more.  All right
 *   dropped    the same decoder: 120 more pictures, every 7th never shown.  All right, and zero-copy must have ended
 *              by the last 60
 *   re-earn    the same decoder: 60 more pictures, all shown.  All right
 *   sync 1st   vaSyncSurface, then export, for every picture (FFmpeg's DRM mapping, VLC), 80 pictures: all right
 *   no sync    export for every picture and never a sync, 80 pictures: all right, and never MPP's buffer
 *   parked     10 pictures taken, one decoded into a spare surface that is never exported nor used again, 110 more
 *              taken: all right, and no MPP buffer before 60 pictures after the parked one (the driver counts in
 *              decoding order: a picture nobody took holds back the ones after it until it is 64 pictures old)
 *   destroy    50 pictures taken, one decoded into a spare surface that is then destroyed unexported, 12 more: all
 *              right, and the 12 must be the surfaces' own buffers again
 *   screenshot export then sync for every picture, and every 25th also read through vaDeriveImage (a screenshot
 *              in a client that takes a handle per picture).  All right
 *   hidden     for each further clip given, one with hidden frames (VP9 or VP8 altrefs): 150 pictures, the hidden
 *              ones decoded and left alone, the others exported and synced.  All shown pictures right
 *   hidden reuse   the same clips: the shown picture before each hidden one goes into a spare surface and is never
 *              taken, the hidden one is decoded into the same surface, and that surface is then exported and
 *              synced (what a client does for a frame it shows again without a decode).  All right, and never
 *              MPP's buffer: the skipped picture was missed the moment its surface was rendered into again
 * With --expect-zero-copy the stages also demand what the rule promises a client that exports and syncs: zero-copy
 * on after 32 + the number of surfaces, kept through the isolated picture, back within a proof in re-earn, on at the
 * 64th picture after the parked one, kept through an occasional screenshot, on and never off with hidden pictures.  Use it where zero-copy can work: MPP's
 * stride for the clip a multiple of 64 and RKVA_ZERO_COPY unset.  Without it those are printed as notes.
 *
 * Build:  cc -O2 -Wall tests/va-kept-handles.c -o va-kept-handles -lva -lva-drm
 * Clips:  tests/va-kept-handles.sh makes them (and builds and runs this).
 * Run:    LIBVA_DRIVER_NAME=rockchip [LIBVA_DRIVERS_PATH=dir] [RK_VAAPI_LOG=file] \
 *             ./va-kept-handles [--expect-zero-copy] plain.ivf [hidden.ivf ...]
 * Result: "PASS: 0 failures", exit status 0.  Exit status 77: not run.  Not meant for RKVA_SYNC_POLL=1 (the kept
 *         stages never sync, and in that mode nothing else brings their pictures in).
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
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/dma-buf.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define MAX_PICS  64
#define POOL      4            /* surfaces per decoder */
#define WANT      15           /* mpv: WL_BUFFERS_WANTED */
#define MAX_KEPT  64
#define PROOF     32           /* the driver's ZC_PROOF: a proof is this plus the decoder's surfaces */
#define WINDOW    64           /* the driver's ZC_WINDOW */
#define SKIP      77

static int  failures;
static bool expect_zc;         /* --expect-zero-copy */
#define FAIL(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); failures++; } while (0)
#define OK(...)   do { printf("  ok:   " __VA_ARGS__); printf("\n"); } while (0)
#define NOTE(...) do { printf("  note: " __VA_ARGS__); printf("\n"); } while (0)
/* something the rule promises a client that exports and syncs: a failure where zero-copy can work
   (--expect-zero-copy), a note elsewhere */
#define PROMISE(cond, ...) do { if (cond) OK(__VA_ARGS__); else if (expect_zc) FAIL("NOT SO: " __VA_ARGS__); else NOTE("NOT SO: " __VA_ARGS__); } while (0)

/* ── the clip (IVF, VP9 profile 0 or VP8) ────────────────────────────────── */
typedef struct {
    const char *path;
    bool     vp8;
    int      w, h, n, nhidden;
    uint8_t *data[MAX_PICS];
    uint32_t size[MAX_PICS];
    bool     hidden[MAX_PICS];           /* decoded, a reference, never shown (an altref) */
    uint64_t ref[MAX_PICS];              /* picture hashes, each read through an export made for that picture */
} Clip;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* one frame of the clip: copied, and classed as shown or hidden the way the driver reads it */
static int clip_add(Clip *c, const uint8_t *p, uint32_t sz) {
    if (c->n == MAX_PICS || sz == 0) return 0;
    uint8_t b = p[0];
    bool shown = true;
    if (c->vp8) shown = (b >> 4) & 1;
    else if ((b >> 6) == 2) {
        int profile = ((b >> 5) & 1) | (((b >> 4) & 1) << 1);
        if (profile != 0) { printf("%s: VP9 profile %d; this test wants 8-bit 4:2:0 (zero-copy is 8-bit only)\n", c->path, profile); return -1; }
        shown = ((b >> 3) & 1) ? true : (b >> 1) & 1;
    }
    if (!(c->data[c->n] = malloc(sz))) return -1;
    memcpy(c->data[c->n], p, sz);
    c->size[c->n] = sz; c->hidden[c->n] = !shown; c->nhidden += !shown; c->n++;
    return 0;
}

static int load_clip(Clip *c, const char *path) {
    memset(c, 0, sizeof *c);
    c->path = path;
    FILE *f = fopen(path, "rb");
    if (!f) { printf("%s: %s\n", path, strerror(errno)); return -1; }
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, f) != 32 || memcmp(hdr, "DKIF", 4)) { printf("%s: not an IVF file\n", path); fclose(f); return -1; }
    uint32_t fourcc = rd32(hdr + 8);
    c->w = hdr[12] | (hdr[13] << 8); c->h = hdr[14] | (hdr[15] << 8);
    c->vp8 = fourcc == FOURCC('V','P','8','0');
    if (!c->vp8 && fourcc != FOURCC('V','P','9','0')) { printf("%s: codec %.4s is not VP9 or VP8\n", path, (const char *)hdr + 8); fclose(f); return -1; }
    int rc = 0;
    while (c->n < MAX_PICS && rc == 0) {
        uint8_t fh[12];
        if (fread(fh, 1, 12, f) != 12) break;
        uint32_t sz = rd32(fh);
        if (sz == 0 || sz > (64u << 20)) break;
        uint8_t *pkt = malloc(sz);
        if (!pkt || fread(pkt, 1, sz, f) != sz) { free(pkt); break; }
        /* A VP9 packet may be a superframe: a hidden frame and the shown one after it, with an index at the end
           (a marker byte 110ssnnn, the frame sizes, the marker again).  A VA client decodes them one by one. */
        uint8_t m = pkt[sz - 1];
        uint32_t frames = (m & 7) + 1u, mag = ((m >> 3) & 3) + 1u, isz = 2 + mag * frames;
        if (!c->vp8 && (m & 0xe0) == 0xc0 && sz > isz && pkt[sz - isz] == m) {
            uint32_t off = 0;
            for (uint32_t k = 0; k < frames && rc == 0; k++) {
                uint32_t fs = 0;
                for (uint32_t j = 0; j < mag; j++) fs |= (uint32_t)pkt[sz - isz + 1 + k * mag + j] << (8 * j);
                if (off + fs > sz - isz) { printf("%s: bad superframe\n", path); rc = -1; break; }
                rc = clip_add(c, pkt + off, fs);
                off += fs;
            }
        } else rc = clip_add(c, pkt, sz);
        free(pkt);
    }
    fclose(f);
    if (rc) return -1;
    if (c->n < 2) { printf("%s: fewer than two frames\n", path); return -1; }
    if (c->hidden[0]) { printf("%s: the first frame is hidden\n", path); return -1; }
    printf("clip %s: %s %dx%d, %d frames, %d of them hidden\n", path, c->vp8 ? "VP8" : "VP9", c->w, c->h, c->n, c->nhidden);
    return 0;
}

/* ── a handle: what the client holds after vaExportSurfaceHandle ─────────── */
typedef struct {
    VASurfaceID sid;
    int         fd;
    uint8_t    *map;
    size_t      len;
    uint32_t    off[2], pitch[2];
    ino_t       ino;                     /* which dma-buf */
} Handle;

static void handle_close(Handle *h) {
    if (h->map) munmap(h->map, h->len);
    if (h->fd >= 0) close(h->fd);
    h->map = NULL; h->fd = -1;
}

static int handle_export(VADisplay dpy, VASurfaceID sid, int height, Handle *h) {
    VADRMPRIMESurfaceDescriptor d;
    struct stat st;
    memset(&d, 0, sizeof d);
    memset(h, 0, sizeof *h); h->fd = -1; h->sid = sid;
    VAStatus s = vaExportSurfaceHandle(dpy, sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d);
    if (s != VA_STATUS_SUCCESS) { printf("  vaExportSurfaceHandle: %s\n", vaErrorStr(s)); return -1; }
    for (unsigned i = 1; i < d.num_objects; i++) close(d.objects[i].fd);
    if (d.num_objects != 1 || d.num_layers != 2) { printf("  unexpected export: %u objects, %u layers\n", d.num_objects, d.num_layers); if (d.num_objects) close(d.objects[0].fd); return -1; }
    h->fd = d.objects[0].fd;
    for (int p = 0; p < 2; p++) { h->off[p] = d.layers[p].offset[0]; h->pitch[p] = d.layers[p].pitch[0]; }
    h->len = (size_t)h->off[1] + (size_t)h->pitch[1] * (size_t)(height / 2);
    h->map = mmap(NULL, h->len, PROT_READ, MAP_SHARED, h->fd, 0);
    if (h->map == MAP_FAILED || fstat(h->fd, &st)) { printf("  mmap or fstat of the exported buffer failed: %s\n", strerror(errno)); h->map = NULL; handle_close(h); return -1; }
    h->ino = st.st_ino;
    return 0;
}

static uint64_t handle_hash(const Handle *h, int w, int height) {
    struct dma_buf_sync a = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ }, z = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
    uint64_t x = 0xcbf29ce484222325ULL;
    ioctl(h->fd, DMA_BUF_IOCTL_SYNC, &a);
    for (int p = 0; p < 2; p++)
        for (int r = 0; r < (p ? height / 2 : height); r++) {
            const uint8_t *q = h->map + h->off[p] + (size_t)r * h->pitch[p];
            for (int k = 0; k < w; k++) { x ^= q[k]; x *= 0x100000001b3ULL; }
        }
    ioctl(h->fd, DMA_BUF_IOCTL_SYNC, &z);
    return x;
}

/* ── decoding ────────────────────────────────────────────────────────────── */
typedef struct { VAConfigID cfg; VAContextID ctx; VASurfaceID sid[MAX_PICS]; int n; } Dec;

static int dec_open(VADisplay dpy, const Clip *c, int nsurf, Dec *d) {
    VASurfaceAttrib a = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                          .value = { .type = VAGenericValueTypeInteger, .value.i = (int)VA_FOURCC_NV12 } };
    VAStatus st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, c->w, c->h, d->sid, nsurf, &a, 1);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateSurfaces: %s\n", vaErrorStr(st)); return -1; }
    d->n = nsurf;
    st = vaCreateConfig(dpy, c->vp8 ? VAProfileVP8Version0_3 : VAProfileVP9Profile0, VAEntrypointVLD, NULL, 0, &d->cfg);
    if (st == VA_STATUS_SUCCESS) {
        st = vaCreateContext(dpy, d->cfg, c->w, c->h, VA_PROGRESSIVE, d->sid, nsurf, &d->ctx);
        if (st == VA_STATUS_SUCCESS) return 0;
        vaDestroyConfig(dpy, d->cfg);
    }
    printf("  no decoder for the clip: %s\n", vaErrorStr(st));
    vaDestroySurfaces(dpy, d->sid, nsurf);
    return -1;
}

static void dec_close(VADisplay dpy, Dec *d) {
    vaDestroyContext(dpy, d->ctx); vaDestroyConfig(dpy, d->cfg);
    if (d->n) vaDestroySurfaces(dpy, d->sid, d->n);
}

/* Frame i of the clip into a surface, up to and including vaEndPicture.  The whole frame goes in as slice data, as
   Chromium sends it; for VP8 the slice parameters say so (slice_data_offset = the first partition's offset: 3 bytes
   of frame tag, 7 more in a key frame), which is how the driver knows that the tag is there to read. */
static VAStatus decode_one(VADisplay dpy, VAContextID ctx, const Clip *c, int i, VASurfaceID sid) {
    VABufferID buf[2] = { VA_INVALID_ID, VA_INVALID_ID }; int nb = 0;
    VAStatus st = vaBeginPicture(dpy, ctx, sid);
    if (st == VA_STATUS_SUCCESS && c->vp8) {
        VASliceParameterBufferVP8 sp;
        memset(&sp, 0, sizeof sp);
        sp.slice_data_size = c->size[i]; sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp.slice_data_offset = (c->data[i][0] & 1) ? 3 : 10;
        st = vaCreateBuffer(dpy, ctx, VASliceParameterBufferType, sizeof sp, 1, &sp, &buf[nb]);
        if (st == VA_STATUS_SUCCESS) nb++;
    }
    if (st == VA_STATUS_SUCCESS) st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType, c->size[i], 1, c->data[i], &buf[nb]);
    if (st == VA_STATUS_SUCCESS) nb++;
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, ctx, buf, nb);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy, ctx);
    for (int k = 0; k < nb; k++) vaDestroyBuffer(dpy, buf[k]);
    return st;
}

/* The picture is in the surface: asked with vaQuerySurfaceStatus, as a client must that shows a kept handle when the
   picture is due and never calls vaSyncSurface.  Up to three seconds. */
static bool wait_ready(VADisplay dpy, VASurfaceID sid) {
    for (int i = 0; i < 1500; i++) {
        VASurfaceStatus stt = VASurfaceRendering;
        if (vaQuerySurfaceStatus(dpy, sid, &stt) == VA_STATUS_SUCCESS && stt == VASurfaceReady) return true;
        struct timespec ts = { 0, 2000000 }; nanosleep(&ts, NULL);
    }
    return false;
}

/* Every frame of the clip into a surface of its own; the shown ones read through an export made for them: right
   with any driver. */
static int reference(VADisplay dpy, Clip *c) {
    Dec d; int rc = 0;
    if (dec_open(dpy, c, c->n, &d)) return -1;
    for (int i = 0; i < c->n && rc == 0; i++) {
        Handle h;
        VAStatus st = decode_one(dpy, d.ctx, c, i, d.sid[i]);
        if (st != VA_STATUS_SUCCESS) { printf("  frame %d: %s\n", i, vaErrorStr(st)); rc = -1; }
        if (rc || c->hidden[i]) continue;
        if ((st = vaSyncSurface(dpy, d.sid[i])) != VA_STATUS_SUCCESS) { printf("  frame %d: %s\n", i, vaErrorStr(st)); rc = -1; }
        else if (handle_export(dpy, d.sid[i], c->h, &h)) rc = -1;
        else { c->ref[i] = handle_hash(&h, c->w, c->h); handle_close(&h); }
    }
    dec_close(dpy, &d);
    for (int i = 0; rc == 0 && i < c->n; i++)
        for (int k = 0; k < i; k++)
            if (!c->hidden[i] && !c->hidden[k] && c->ref[i] == c->ref[k]) { printf("  frames %d and %d hash the same: the clip must move in every frame\n", k, i); rc = -1; }
    return rc;
}

/* ── a client that keeps handles (buffer_check / buffer_create in mpv's video/out/vo_dmabuf_wayland.c) ──────────
   pool surfaces used in turn, pics pictures.  Its handles are forgotten at picture `first` and then every `gap`
   pictures, `resets` times in all (0 = for ever).  drop: at each reset one more picture is decoded first and never
   shown, as at a seek in mpv, which holds a decoded frame it has not shown; without it the reset is a VO
   reconfiguration.  sync: 0 = it never calls vaSyncSurface, 1 = on the pictures it exports, 2 = on every picture it
   shows, 3 = it never does, but every picture it shows is then read by somebody else through vaSyncSurface and
   vaDeriveImage (a screenshot of the frame on screen). */
static void run_keeper(VADisplay dpy, const Clip *c, const char *name, int pool, int pics, int first, int gap, int resets, bool drop, int sync) {
    Dec d; Handle kept[MAX_KEPT]; int nkept = 0, done = 0, slot = 0, frame = 0;
    int through_kept = 0, bad = 0, first_bad = -1, mpp = 0;
    ino_t own[MAX_PICS]; bool have_own[MAX_PICS] = { false };
    if (dec_open(dpy, c, pool, &d)) { FAIL("%s: no decoder", name); return; }
    for (int t = 0; t < pics; t++) {
        if (t >= first && (t - first) % gap == 0 && (!resets || done < resets)) {
            if (drop) {
                VAStatus st = decode_one(dpy, d.ctx, c, frame++ % c->n, d.sid[slot++ % pool]);
                if (st != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: decode: %s", name, t, vaErrorStr(st)); break; }
            }
            while (nkept) handle_close(&kept[--nkept]);
            done++;
        }
        int i = frame++ % c->n, sl = slot++ % pool; VASurfaceID sid = d.sid[sl];
        VAStatus st = decode_one(dpy, d.ctx, c, i, sid);
        if (st != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: decode: %s", name, t, vaErrorStr(st)); break; }
        if (!wait_ready(dpy, sid)) { FAIL("%s: picture %d was not ready after three seconds", name, t); break; }
        Handle *h = NULL;
        if (nkept >= WANT)                                /* enough buffers: use the newest one made for this surface */
            for (int k = nkept - 1; k >= 0 && !h; k--) if (kept[k].sid == sid) h = &kept[k];
        if (h) {
            through_kept++;
            if (sync == 2 && (st = vaSyncSurface(dpy, sid)) != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: vaSyncSurface: %s", name, t, vaErrorStr(st)); break; }
        } else {
            if (nkept == MAX_KEPT) { FAIL("%s: more than %d handles", name, MAX_KEPT); break; }
            if (handle_export(dpy, sid, c->h, &kept[nkept])) { FAIL("%s: picture %d: export failed", name, t); break; }
            h = &kept[nkept++];
            if ((sync == 1 || sync == 2) && (st = vaSyncSurface(dpy, sid)) != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: vaSyncSurface: %s", name, t, vaErrorStr(st)); break; }
            if (!have_own[sl]) { own[sl] = h->ino; have_own[sl] = true; }   /* a surface's first export cannot be zero-copy */
            if (h->ino != own[sl]) mpp++;
        }
        if (handle_hash(h, c->w, c->h) != c->ref[i]) { if (first_bad < 0) first_bad = t; bad++; }
        if (sync == 3) {                                  /* the screenshot of the frame on screen */
            VAImage img;
            if ((st = vaSyncSurface(dpy, sid)) != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: vaSyncSurface: %s", name, t, vaErrorStr(st)); break; }
            if ((st = vaDeriveImage(dpy, sid, &img)) != VA_STATUS_SUCCESS) { FAIL("%s: picture %d: vaDeriveImage: %s", name, t, vaErrorStr(st)); break; }
            vaDestroyImage(dpy, img.image_id);
        }
    }
    if (bad) FAIL("%s: %d of %d pictures read through the client's handle show another picture than the one decoded into the surface (first: picture %d; %d read through a kept handle, %d handles were MPP's buffer)", name, bad, pics, first_bad, through_kept, mpp);
    else if (!through_kept) FAIL("%s: no picture was read through a kept handle: the stage did not run as meant", name);
    else if (mpp) FAIL("%s: all %d pictures right, but %d handles given to this client were MPP's buffer: only luck kept them right", name, pics, mpp);
    else OK("%s: all %d pictures right, %d of them through a kept handle, no handle was MPP's buffer", name, pics, through_kept);
    while (nkept) handle_close(&kept[--nkept]);
    dec_close(dpy, &d);
}

/* ── a client that takes a new handle for every picture it shows ─────────── */
typedef struct {
    VADisplay dpy; const Clip *c; Dec d;
    int  order;                          /* 0 = export only, 1 = export then vaSyncSurface, 2 = vaSyncSurface then export */
    int  t;                              /* pictures decoded so far */
    ino_t own[MAX_PICS]; bool have_own[MAX_PICS];
    int  shown, bad, first_bad, mpp, first_mpp;   /* since xp_phase(); first_mpp counts shown pictures */
    bool last_mpp;                       /* the last picture shown came through MPP's buffer */
    bool broken;
} Xp;

static void xp_phase(Xp *x) { x->shown = x->bad = x->mpp = 0; x->first_bad = x->first_mpp = -1; }

static bool xp_open(Xp *x, VADisplay dpy, const Clip *c, int nsurf, int order) {
    memset(x, 0, sizeof *x);
    x->dpy = dpy; x->c = c; x->order = order;
    xp_phase(x);
    if (dec_open(dpy, c, nsurf, &x->d)) { FAIL("no decoder"); return false; }
    return true;
}

/* The clip's next frame into surface slot sl; if show (and the frame is not a hidden one) it is taken and compared.
   Returns false when the stage must stop. */
static bool xp_picture(Xp *x, int sl, bool show) {
    int i = x->t % x->c->n, t = x->t; VASurfaceID sid = x->d.sid[sl]; Handle h;
    VAStatus st = decode_one(x->dpy, x->d.ctx, x->c, i, sid);
    if (st != VA_STATUS_SUCCESS) { FAIL("picture %d: decode: %s", t, vaErrorStr(st)); x->broken = true; return false; }
    x->t++;
    if (!show || x->c->hidden[i]) return true;            /* decoded, never shown: no export, no sync */
    if (x->order == 2 && (st = vaSyncSurface(x->dpy, sid)) != VA_STATUS_SUCCESS) { FAIL("picture %d: vaSyncSurface: %s", t, vaErrorStr(st)); x->broken = true; return false; }
    if (handle_export(x->dpy, sid, x->c->h, &h)) { FAIL("picture %d: export failed", t); x->broken = true; return false; }
    if (x->order == 1 && (st = vaSyncSurface(x->dpy, sid)) != VA_STATUS_SUCCESS) { FAIL("picture %d: vaSyncSurface: %s", t, vaErrorStr(st)); handle_close(&h); x->broken = true; return false; }
    if (!x->have_own[sl]) { x->own[sl] = h.ino; x->have_own[sl] = true; }   /* a surface's first export cannot be zero-copy */
    x->last_mpp = h.ino != x->own[sl];
    if (x->last_mpp) { x->mpp++; if (x->first_mpp < 0) x->first_mpp = x->shown; }
    if (handle_hash(&h, x->c->w, x->c->h) != x->c->ref[i]) { if (x->first_bad < 0) x->first_bad = t; x->bad++; }
    x->shown++;
    handle_close(&h);
    return true;
}

static void xp_right(const Xp *x, const char *name) {
    if (x->broken) return;
    if (x->bad) FAIL("%s: %d of %d pictures are wrong (first: picture %d)", name, x->bad, x->shown, x->first_bad);
    else OK("%s: all %d pictures are right (%d through MPP's buffer)", name, x->shown, x->mpp);
}

static void run_export(VADisplay dpy, const Clip *c) {
    Xp x; int proof = PROOF + POOL;
    printf("== export, isolated, dropped, re-earn: export then vaSyncSurface for every picture shown, %d surfaces\n", POOL);
    if (!xp_open(&x, dpy, c, POOL, 1)) return;
    for (int k = 0; k < 120 && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, "export");
    if (!x.broken) {
        if (x.first_mpp >= 0 && x.first_mpp < 16) FAIL("export: MPP's buffer handed out after only %d pictures: a client that keeps its first %d handles would show other pictures through them", x.first_mpp, WANT);
        else PROMISE(x.first_mpp >= 0 && x.first_mpp <= proof + 2, "export: zero-copy on after %d pictures taken (a proof is %d; -1 = never)", x.first_mpp, proof);
    }
    xp_phase(&x);
    if (!x.broken) xp_picture(&x, x.t % POOL, false);
    for (int k = 0; k < 40 && !x.broken && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, "isolated");
    if (!x.broken) PROMISE(x.mpp == x.shown, "isolated: one picture never shown did not end zero-copy (%d of the %d after it through MPP's buffer)", x.mpp, x.shown);
    xp_phase(&x);
    int late = 0, dropped = 0;
    for (int k = 0; k < 120 && !x.broken; k++) {
        bool show = k % 7 != 3;
        dropped += !show;
        if (!xp_picture(&x, x.t % POOL, show)) break;
        if (show && k >= 60 && x.last_mpp) late++;
    }
    xp_right(&x, "dropped");
    if (!x.broken) {
        if (late) FAIL("dropped: %d of the last 60 pictures still came through MPP's buffer, with every 7th picture never shown", late);
        else OK("dropped: zero-copy ended (%d pictures never shown; none of the last 60 through MPP's buffer)", dropped);
    }
    xp_phase(&x);
    for (int k = 0; k < 60 && !x.broken && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, "re-earn");
    if (!x.broken) PROMISE(x.first_mpp >= 0 && x.first_mpp <= proof + 2, "re-earn: zero-copy back after %d pictures taken (a proof is %d; -1 = not back)", x.first_mpp, proof);
    dec_close(dpy, &x.d);
}

static void run_order(VADisplay dpy, const Clip *c, int order) {
    Xp x; const char *name = order == 2 ? "sync 1st" : "no sync";
    printf("== %s: %s for every picture, 80 pictures\n", name, order == 2 ? "vaSyncSurface then export" : "export and never a vaSyncSurface");
    if (!xp_open(&x, dpy, c, POOL, order)) return;
    for (int k = 0; k < 80 && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, name);
    if (!x.broken && order == 0) {
        if (x.mpp) FAIL("no sync: %d pictures came through MPP's buffer for a client that never called vaSyncSurface (a client that keeps handles looks the same)", x.mpp);
        else OK("no sync: never MPP's buffer");
    }
    dec_close(dpy, &x.d);
}

static void run_parked(VADisplay dpy, const Clip *c) {
    Xp x; int at;
    printf("== parked: 10 pictures taken, one left in a spare surface, 110 more taken\n");
    if (!xp_open(&x, dpy, c, POOL + 1, 1)) return;
    for (int k = 0; k < 10 && xp_picture(&x, x.t % POOL, true); k++) ;
    if (!x.broken) xp_picture(&x, POOL, false);           /* the spare surface: never exported, never used again */
    at = x.shown;
    for (int k = 0; k < 110 && !x.broken && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, "parked");
    if (!x.broken) {
        if (x.first_mpp >= 0 && x.first_mpp < at + WINDOW - 4) FAIL("parked: MPP's buffer %d pictures after one that nobody took: it did not hold back the count (its age limit is %d)", x.first_mpp - at, WINDOW);
        else PROMISE(x.first_mpp >= 0 && x.first_mpp <= at + WINDOW + 2, "parked: zero-copy on %d pictures after the parked one (its age limit is %d; a negative number = never)", x.first_mpp - at, WINDOW);
    }
    dec_close(dpy, &x.d);
}

static void run_destroy(VADisplay dpy, const Clip *c) {
    Xp x;
    printf("== destroy: 50 pictures taken, one decoded into a spare surface that is destroyed unexported, 12 more\n");
    if (!xp_open(&x, dpy, c, POOL + 1, 1)) return;
    for (int k = 0; k < 50 && xp_picture(&x, x.t % POOL, true); k++) ;
    bool was_on = x.last_mpp;
    if (!x.broken && xp_picture(&x, POOL, false)) {
        vaDestroySurfaces(dpy, &x.d.sid[POOL], 1);
        x.d.n = POOL;
    }
    xp_phase(&x);
    for (int k = 0; k < 12 && !x.broken && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_right(&x, "destroy");
    if (!x.broken) {
        if (x.mpp) FAIL("destroy: %d of the 12 pictures after it came through MPP's buffer: a picture destroyed unexported did not count as missed", x.mpp);
        else if (was_on) OK("destroy: zero-copy was on and went off with the picture that was destroyed unexported");
        else PROMISE(false, "destroy: zero-copy was on before the surface was destroyed (so that its going off could be seen)");
    }
    dec_close(dpy, &x.d);
}

static void run_hidden(VADisplay dpy, const Clip *c) {
    Xp x; int off_after_on = 0, hidden = 0; bool on = false;
    printf("== hidden: %s, %d of %d frames hidden; 150 pictures, the shown ones exported and synced\n", c->path, c->nhidden, c->n);
    if (!xp_open(&x, dpy, c, POOL, 1)) return;
    for (int k = 0; k < 150 && !x.broken; k++) {
        bool hid = c->hidden[x.t % c->n];
        hidden += hid;
        if (!xp_picture(&x, x.t % POOL, true)) break;
        if (hid) continue;
        if (x.last_mpp) on = true; else if (on) off_after_on++;
    }
    xp_right(&x, "hidden");
    if (!x.broken) PROMISE(on && !off_after_on, "hidden: zero-copy came on (after %d pictures taken; -1 = never) and stayed on through %d hidden pictures (%d shown pictures after it came on were copies)", x.first_mpp, hidden, off_after_on);
    dec_close(dpy, &x.d);
}

/* A client that takes a handle for every picture and now and then also reads one through an image (a screenshot):
   each such picture costs it a proof, which its credit covers when the screenshots are 25 pictures apart. */
static void run_screenshot(VADisplay dpy, const Clip *c) {
    Xp x; int shots = 0;
    printf("== screenshot: export then vaSyncSurface for every picture; after 100, every 25th also read through vaDeriveImage\n");
    if (!xp_open(&x, dpy, c, POOL, 1)) return;
    for (int k = 0; k < 100 && xp_picture(&x, x.t % POOL, true); k++) ;
    xp_phase(&x);
    for (int k = 0; k < 100 && !x.broken; k++) {
        int sl = x.t % POOL;
        if (!xp_picture(&x, sl, true)) break;
        if (k % 25 == 10) {
            VAImage img;
            VAStatus st = vaDeriveImage(dpy, x.d.sid[sl], &img);
            if (st != VA_STATUS_SUCCESS) { FAIL("screenshot: vaDeriveImage: %s", vaErrorStr(st)); x.broken = true; break; }
            vaDestroyImage(dpy, img.image_id);
            shots++;
        }
    }
    xp_right(&x, "screenshot");
    if (!x.broken) PROMISE(x.mpp == x.shown, "screenshot: %d screenshots did not end zero-copy (%d of %d pictures through MPP's buffer)", shots, x.mpp, x.shown);
    dec_close(dpy, &x.d);
}

/* The verdict in vaBeginPicture.  The shown picture before each hidden one goes into a spare surface and is never
   taken; the hidden picture is then decoded into the same surface, and the surface exported and synced (what a
   client does for a frame it shows again without a decode).  The skipped picture was missed when its surface was
   rendered into again, so with one in every dozen or two skipped the credit never reaches a proof.  A driver that
   left the verdict to the numbering of the surface's next picture would take that export and sync for the skipped
   picture's. */
static void run_hidden_reuse(VADisplay dpy, const Clip *c) {
    Xp x; int skipped = 0;
    printf("== hidden reuse: %s; the shown picture before each hidden one left untaken in a spare surface, the hidden one decoded over it, that surface then exported and synced\n", c->path);
    if (!xp_open(&x, dpy, c, POOL + 1, 1)) return;
    for (int k = 0; k < 200 && !x.broken; k++) {
        int i = x.t % c->n;
        if (!c->hidden[i] && c->hidden[(i + 1) % c->n]) {
            Handle h;
            if (!xp_picture(&x, POOL, false) || !xp_picture(&x, POOL, false)) break;   /* the shown one, untaken; the hidden one over it */
            if (handle_export(dpy, x.d.sid[POOL], c->h, &h)) { FAIL("hidden reuse: export failed"); x.broken = true; break; }
            if (vaSyncSurface(dpy, x.d.sid[POOL]) != VA_STATUS_SUCCESS) { FAIL("hidden reuse: vaSyncSurface failed"); x.broken = true; }
            handle_close(&h);
            skipped++; k++;
            continue;
        }
        if (!xp_picture(&x, x.t % POOL, true)) break;
    }
    xp_right(&x, "hidden reuse");
    if (!x.broken) {
        if (skipped < 4) FAIL("hidden reuse: only %d pictures skipped: the stage did not run as meant", skipped);
        else if (x.mpp) FAIL("hidden reuse: %d pictures came through MPP's buffer (first after %d taken) although %d pictures were never taken: a picture whose surface was rendered into again by a hidden one was not counted as missed", x.mpp, x.first_mpp, skipped);
        else OK("hidden reuse: never MPP's buffer (%d pictures skipped, %d taken)", skipped, x.shown);
    }
    dec_close(dpy, &x.d);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int a = 1;
    if (a < argc && !strcmp(argv[a], "--expect-zero-copy")) { expect_zc = true; a++; }
    if (argc - a < 1 || argc - a > 5) {
        printf("usage: %s [--expect-zero-copy] plain.ivf [hidden.ivf ...]\n"
               "       plain.ivf: VP9 profile 0 or VP8, no hidden frames; hidden.ivf: one with altrefs (see va-kept-handles.sh)\n", argv[0]);
        return SKIP;
    }
    static Clip clip[5]; int nclip = argc - a;
    for (int i = 0; i < nclip; i++) if (load_clip(&clip[i], argv[a + i])) return SKIP;
    if (clip[0].nhidden) { printf("%s has hidden frames: the first clip must have none (encode with -auto-alt-ref 0 -lag-in-frames 0)\n", clip[0].path); return SKIP; }

    const char *nodes[] = { "/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/renderD130", "/dev/dri/card0", NULL };
    VADisplay dpy = NULL; int fd = -1, maj, min;
    for (int i = 0; nodes[i]; i++) {
        fd = open(nodes[i], O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        dpy = vaGetDisplayDRM(fd);
        if (dpy && vaInitialize(dpy, &maj, &min) == VA_STATUS_SUCCESS) { printf("VA %d.%d on %s: %s\n", maj, min, nodes[i], vaQueryVendorString(dpy)); break; }
        dpy = NULL; close(fd); fd = -1;
    }
    if (!dpy) { printf("no VA display\n"); return SKIP; }

    const Clip *c = &clip[0];
    printf("== reference: every frame through an export of its own\n");
    for (int i = 0; i < nclip; i++)
        if (reference(dpy, &clip[i])) { printf("no reference pictures for %s\n", clip[i].path); vaTerminate(dpy); close(fd); return SKIP; }

    printf("== kept: handles kept per surface once %d are held, forgotten every 60 pictures, never a vaSyncSurface\n", WANT);
    run_keeper(dpy, c, "kept", POOL, 240, 60, 60, 0, false, 0);
    printf("== reconfig: the same client; from picture 40 on its handles are forgotten several times with nothing dropped, then it plays on\n");
    static const struct { int pool, gap, resets; } rc[] = {
        { 4, 1, 30 }, { 4, 2, 30 }, { 4, 3, 30 }, { 4, 5, 20 }, { 4, 8, 12 }, { 4, 10, 10 }, { 4, 12, 4 }, { 4, 12, 8 },
        { 4, 13, 3 }, { 4, 14, 7 }, { 4, 15, 6 }, { 4, 20, 5 }, { 12, 10, 5 }, { 12, 12, 4 }, { 12, 13, 8 } };
    for (unsigned k = 0; k < sizeof rc / sizeof rc[0]; k++) {
        char name[64];
        snprintf(name, sizeof name, "reconfig (%d surfaces, %d resets %d apart)", rc[k].pool, rc[k].resets, rc[k].gap);
        run_keeper(dpy, c, name, rc[k].pool, 220, 40, rc[k].gap, rc[k].resets, false, 0);
    }
    printf("== kept+sync: a client that keeps handles and syncs the pictures it exports; a seek every 40 pictures leaves one decoded picture unshown\n");
    run_keeper(dpy, c, "kept+sync", POOL, 240, 40, 40, 0, true, 1);
    printf("== kept, all synced: a client that keeps handles and syncs every picture it shows; a seek every 60 pictures leaves one decoded picture unshown\n");
    run_keeper(dpy, c, "kept, all synced", POOL, 240, 60, 60, 0, true, 2);
    printf("== shot: handles kept, never a vaSyncSurface of its own; every picture shown is then read through vaSyncSurface + vaDeriveImage; reconfigurations with nothing dropped, then seeks\n");
    static const struct { int pool, gap, resets; } sh[] = {
        { 4, 12, 3 }, { 4, 12, 5 }, { 12, 12, 4 }, { 12, 10, 8 }, { 16, 12, 6 }, { 4, 60, 3 } };
    for (unsigned k = 0; k < sizeof sh / sizeof sh[0]; k++) {
        char name[64];
        snprintf(name, sizeof name, "shot+reconfig (%d surfaces, %d resets %d apart)", sh[k].pool, sh[k].resets, sh[k].gap);
        run_keeper(dpy, c, name, sh[k].pool, 220, 40, sh[k].gap, sh[k].resets, false, 3);
    }
    run_keeper(dpy, c, "shot+seek", 12, 240, 60, 60, 0, true, 3);
    run_export(dpy, c);
    run_order(dpy, c, 2);
    run_order(dpy, c, 0);
    run_parked(dpy, c);
    run_destroy(dpy, c);
    run_screenshot(dpy, c);
    for (int i = 1; i < nclip; i++) {
        if (!clip[i].nhidden) { NOTE("%s has no hidden frame: the hidden stages are not run for it", clip[i].path); continue; }
        run_hidden(dpy, &clip[i]);
        run_hidden_reuse(dpy, &clip[i]);
    }
    if (nclip == 1) NOTE("no clip with hidden frames given: the hidden stages were not run");

    vaTerminate(dpy); close(fd);
    for (int i = 0; i < nclip; i++) for (int k = 0; k < MAX_PICS; k++) free(clip[i].data[k]);
    printf("%s: %d failure%s%s\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s",
           expect_zc ? "" : " (what zero-copy promises is reported in notes only: no --expect-zero-copy)");
    return failures ? 1 : 0;
}
