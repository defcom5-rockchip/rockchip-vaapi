/* va-import-surfaces — are surfaces created from the client's own dma-bufs really those buffers?
 *
 * vaCreateSurfaces with VASurfaceAttribMemoryType = DRM_PRIME_2 or DRM_PRIME plus an external buffer descriptor must
 * give a surface that IS the client's dma-buf: pictures decoded into it land in that buffer, an export hands the same
 * buffer back, and a request the driver cannot honour fails.  Up to 4.0.0 the driver answered success and decoded into
 * a private buffer; Chromium, which imports its pooled frames again when it re-initialises a decoder without a change
 * of frame format (YouTube going from VP9 to AV1 at one resolution), then showed the old stream's last pictures for
 * minutes.  This test needs no browser.  It allocates dma-bufs from a dma-heap and checks:
 *
 *   reference   each clip decoded into ordinary (driver-allocated) surfaces; the pictures are hashed
 *   import      the first clip decoded into surfaces imported with DRM_PRIME_2 (composed and separate layers, a layout
 *               wider and taller than the driver's own): the client's buffers must hold the reference pictures, their
 *               padding must be untouched, and vaExportSurfaceHandle must return the same dma-buf and layout
 *   re-create   context and surfaces destroyed, new surfaces imported over the SAME buffers with DRM_PRIME (the
 *               descriptor Chromium sends), the client's fds closed at once, and the second clip -- another codec if
 *               you pass one -- decoded: the buffers must now hold the second clip (the Chromium case; an old driver
 *               leaves the first clip in them)
 *   pool        the Chromium sequence with the driver's own buffers: surfaces allocated by the driver and exported
 *               (one per call, usage hint only), the first clip decoded, context and surfaces destroyed, the exported
 *               dma-bufs imported again, one vaCreateSurfaces(DRM_PRIME) call each, plus one new driver-allocated
 *               surface in the same context, and the second clip decoded: every frame must show the second clip
 *               (an old driver leaves the first clip in the re-imported ones: "the stale-picture bug").  Where the
 *               driver offers video processing (RKVA_VPP=1 for this program) every pooled surface is first cleared
 *               with a blit from a 16x16 surface of zeros, as Chromium 160 and newer does before it decodes into
 *               one: the pictures must come out the same, and a re-imported buffer must be zero after its clear
 *   crop        a buffer with room for half the clip's height (its chroma plane is short) and the clip's full
 *               pictures: only what fits may be written
 *   depth       a buffer of the other bit depth than the stream: nothing may be written, vaEndPicture must refuse
 *               the picture when the profile names the depth, vaSyncSurface must report an error when it does not
 *               (the context is then opened with the wrong VP9 profile on purpose), and the surface must go on
 *               describing itself as it was created
 *   no sync     one surface synced and exported after each of 40 decodes into it (which turns the driver's
 *               zero-copy on: it wants 32 pictures in a row, plus one per surface, each exported and synced by the
 *               client), then another imported surface read without vaSyncSurface: the picture must be in the
 *               client's buffer
 *   pending     decoder and surfaces destroyed while pictures are still being decoded
 *   id reuse    a finished surface kept past its decoder and used while the next decoder, which gets the same context
 *               id, exists
 *   rejects     descriptions the driver cannot honour must fail, one by one, each with the status that fits; the
 *               count of open descriptors must be the same before and after
 *
 * What this test cannot show:
 *   - AV1.  The failure in the field was VP9 -> AV1, and the AV1 path has code of its own for imported surfaces (the
 *     refusal of a picture of the other depth, the importer classification, the start window).  A VA client has to
 *     supply every AV1 picture parameter, which needs a stream parser this file does not have; the clips are VP9 and
 *     VP8.  AV1 on imported surfaces is checked by the browser run only (YouTube VP9 -> AV1 in Chromium).
 *   - That the id-reuse stage would fail without the fix it is about: what goes wrong there is the AV1 pacing of the
 *     new decoder, which cannot be seen from here.  The stage only shows that the old surface still works.
 *   - Cache synchronisation: the default heap is uncached, and a CPU reading what a CPU wrote sees it either way.
 *   - "The same buffer" is judged by st_ino, which needs a kernel that gives every dma-buf its own inode (6.1 does).
 * Whatever a run could not check is named on its last line.
 *
 * Build (on the board):
 *   cc -O2 -Wall -o va-import-surfaces tests/va-import-surfaces.c -lva -lva-drm
 * Clips: two short clips of one size and bit depth without hidden frames, the first one VP9, at a size where the
 * driver's own layout has more rows than the picture (1920x1080: 1088), e.g.
 *   ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 8 -c:v libvpx-vp9 -pix_fmt yuv420p \
 *          -auto-alt-ref 0 -lag-in-frames 0 a-vp9.ivf
 *   ffmpeg -f lavfi -i mandelbrot=size=1920x1080:rate=30 -frames:v 8 -c:v libvpx -pix_fmt yuv420p \
 *          -auto-alt-ref 0 -lag-in-frames 0 b-vp8.ivf
 * (tests/va-import-surfaces.sh makes them, a 10-bit pair too, builds this file and runs it.)
 * Run:
 *   LIBVA_DRIVER_NAME=rockchip [LIBVA_DRIVERS_PATH=dir] ./va-import-surfaces a-vp9.ivf b-vp8.ivf
 *   ./va-import-surfaces --rejects-only          (no clips, no decode: the import and reject checks only)
 * IMPORT_HEAP=/dev/dma_heap/<name> picks the heap (default: system-uncached, then system, then /dev/udmabuf, which
 * makes dma-bufs from memfds where no heap may be opened).
 * Exit status: 0 = PASS, 1 = FAIL, 77 = could not run (no VA display, no dma-heap, unusable clips).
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
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <linux/dma-heap.h>
#include <linux/dma-buf.h>
#include <linux/udmabuf.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_NV12   FOURCC('N','V','1','2')
#define DRM_P010   FOURCC('P','0','1','0')
#define DRM_R8     FOURCC('R','8',' ',' ')
#define DRM_GR88   FOURCC('G','R','8','8')
#define DRM_R16    FOURCC('R','1','6',' ')
#define DRM_GR1616 FOURCC('G','R','3','2')
#define MAX_PICS   8
#define SENTINEL   0x5a
#define E_FORMAT_  VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT
#define SKIP       77

static int failures;
#define FAIL(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); failures++; } while (0)
#define OK(...)   do { printf("  ok:   " __VA_ARGS__); printf("\n"); } while (0)

/* what could not be checked in this run: named on the last line, so that a PASS says what it does not cover */
static char not_run[512];
static void note_not_run(const char *what) {
    if (strstr(not_run, what)) return;
    size_t n = strlen(not_run);
    snprintf(not_run + n, sizeof not_run - n, "%s%s", n ? "; " : "", what);
    printf("  note: not run: %s\n", what);
}

/* open file descriptors of this process: a refusal or a destroy that leaves one behind shows here */
static int nfds(void) {
    int n = 0; DIR *d = opendir("/proc/self/fd"); struct dirent *e;
    if (!d) return -1;
    while ((e = readdir(d))) if (e->d_name[0] != '.') n++;
    closedir(d);
    return n - 1;                                         /* the directory's own descriptor */
}

/* ── clips (IVF) ─────────────────────────────────────────────────────────── */
typedef struct {
    const char *path;
    uint32_t    fourcc;                  /* 'VP90' or 'VP80' */
    int         w, h, n;
    bool        ten;                     /* VP9 profile 2 */
    uint8_t    *data[MAX_PICS];
    uint32_t    size[MAX_PICS];
    uint64_t    ref[MAX_PICS];           /* picture hashes from ordinary surfaces */
    uint64_t    top[MAX_PICS];           /* the same for the top half of each picture (the crop stage) */
} Clip;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static bool shown(const Clip *c, int i) {
    const uint8_t *d = c->data[i];
    if (c->fourcc == FOURCC('V','P','8','0')) return (d[0] >> 4) & 1;
    uint8_t b = d[0];                                 /* VP9 uncompressed header, as the driver reads it */
    if ((b >> 6) != 2) return true;
    int profile = ((b >> 5) & 1) | (((b >> 4) & 1) << 1);
    if (profile != 3) return ((b >> 3) & 1) ? true : (b >> 1) & 1;
    return ((b >> 2) & 1) ? true : b & 1;
}

static int load_clip(Clip *c, const char *path) {
    memset(c, 0, sizeof *c);
    c->path = path;
    FILE *f = fopen(path, "rb");
    if (!f) { printf("%s: %s\n", path, strerror(errno)); return -1; }
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, f) != 32 || memcmp(hdr, "DKIF", 4)) { printf("%s: not an IVF file\n", path); fclose(f); return -1; }
    c->fourcc = rd32(hdr + 8);
    c->w = hdr[12] | (hdr[13] << 8); c->h = hdr[14] | (hdr[15] << 8);
    if (c->fourcc != FOURCC('V','P','9','0') && c->fourcc != FOURCC('V','P','8','0')) {
        printf("%s: codec %.4s is not VP9 or VP8\n", path, (const char *)hdr + 8); fclose(f); return -1;
    }
    while (c->n < MAX_PICS) {
        uint8_t fh[12];
        if (fread(fh, 1, 12, f) != 12) break;
        uint32_t sz = rd32(fh);
        if (sz == 0 || sz > (64u << 20)) break;
        c->data[c->n] = malloc(sz);
        if (!c->data[c->n] || fread(c->data[c->n], 1, sz, f) != sz) break;
        c->size[c->n++] = sz;
    }
    fclose(f);
    if (c->n < 2) { printf("%s: fewer than two frames\n", path); return -1; }
    if (c->fourcc == FOURCC('V','P','9','0')) {
        uint8_t b = c->data[0][0];
        int profile = ((b >> 5) & 1) | (((b >> 4) & 1) << 1);
        if (profile == 1 || profile == 3) { printf("%s: VP9 profile %d is not 4:2:0\n", path, profile); return -1; }
        c->ten = profile == 2;
    }
    for (int i = 0; i < c->n; i++)
        if (!shown(c, i)) { printf("%s: frame %d is hidden; encode with -auto-alt-ref 0 -lag-in-frames 0\n", path, i); return -1; }
    printf("clip %s: %.4s %dx%d %s, %d frames used\n", path, (const char *)&c->fourcc, c->w, c->h, c->ten ? "10-bit" : "8-bit", c->n);
    return 0;
}

/* ── hashing a 4:2:0 two-plane picture (visible samples only) ────────────── */
static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n) { while (n--) { h ^= *p++; h *= 0x100000001b3ULL; } return h; }

static uint64_t hash_planes(const uint8_t *y, uint32_t ypitch, const uint8_t *uv, uint32_t uvpitch, int w, int h, bool ten) {
    size_t row = (size_t)w * (ten ? 2 : 1);
    uint64_t x = 0xcbf29ce484222325ULL;
    for (int r = 0; r < h; r++)     x = fnv(x, y  + (size_t)r * ypitch,  row);
    for (int r = 0; r < h / 2; r++) x = fnv(x, uv + (size_t)r * uvpitch, row);
    return x;
}

/* ── the client's buffers ────────────────────────────────────────────────── */
typedef struct {
    int      fd;                         /* -1 once the client closed it */
    uint8_t *map;
    size_t   size;
    uint32_t pitch, rows;                /* bytes per row; luma rows before the chroma plane */
    size_t   stated;                     /* the size the descriptor states: the whole buffer unless a stage says less */
    ino_t    ino;
} Buf;

static int heap_fd = -1;
static const char *heap_name = "";
static bool heap_udmabuf;                /* /dev/udmabuf: dma-bufs made from memfds, where no dma-heap may be opened */

static int heap_open(void) {
    const char *env = getenv("IMPORT_HEAP");
    const char *names[] = { env, "/dev/dma_heap/system-uncached", "/dev/dma_heap/system", "/dev/udmabuf", NULL };
    for (int i = env ? 0 : 1; names[i]; i++) {
        heap_udmabuf = strstr(names[i], "udmabuf") != NULL;
        heap_fd = open(names[i], (heap_udmabuf ? O_RDWR : O_RDONLY) | O_CLOEXEC);
        if (heap_fd >= 0) { heap_name = names[i]; return 0; }
        if (env) break;
    }
    return -1;
}

static int heap_alloc(size_t size, int fd_flags) {
    if (heap_udmabuf) {
        if ((fd_flags & O_ACCMODE) != O_RDWR) { errno = ENOTSUP; return -1; }      /* udmabuf fds are read-write */
        size = (size + 4095) & ~(size_t)4095;
        int m = memfd_create("va-import-surfaces", MFD_ALLOW_SEALING | MFD_CLOEXEC);
        if (m < 0) return -1;
        if (ftruncate(m, (off_t)size) != 0 || fcntl(m, F_ADD_SEALS, F_SEAL_SHRINK) != 0) { close(m); return -1; }
        struct udmabuf_create c = { .memfd = (uint32_t)m, .flags = UDMABUF_FLAGS_CLOEXEC, .offset = 0, .size = size };
        int b = ioctl(heap_fd, UDMABUF_CREATE, &c);
        close(m);
        return b;
    }
    struct dma_heap_allocation_data a = { .len = size, .fd_flags = (uint32_t)fd_flags };
    return ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &a) == 0 ? (int)a.fd : -1;
}

static void cpu_access(int fd, bool begin, bool write) {
    struct dma_buf_sync s = { .flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | (write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ) };
    if (fd >= 0) ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

static int buf_make(Buf *b, uint32_t pitch, uint32_t rows) {
    memset(b, 0, sizeof *b);
    b->pitch = pitch; b->rows = rows;
    b->size = (size_t)pitch * rows + (size_t)pitch * (rows / 2);
    b->stated = b->size;
    b->fd = heap_alloc(b->size, O_RDWR | O_CLOEXEC);
    if (b->fd < 0) { printf("dma-heap %s: allocation of %zu bytes failed: %s\n", heap_name, b->size, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(b->fd, &st) == 0) b->ino = st.st_ino;
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (b->map == MAP_FAILED) { printf("mmap of a %zu byte dma-buf failed: %s\n", b->size, strerror(errno)); close(b->fd); b->fd = -1; b->map = NULL; return -1; }
    cpu_access(b->fd, true, true);
    memset(b->map, SENTINEL, b->size);
    cpu_access(b->fd, false, true);
    return 0;
}

static void buf_free(Buf *b) {
    if (b->map) munmap(b->map, b->size);
    if (b->fd >= 0) close(b->fd);
    b->map = NULL; b->fd = -1;
}

static uint64_t buf_hash(const Buf *b, int w, int h, bool ten) {
    cpu_access(b->fd, true, false);
    uint64_t x = hash_planes(b->map, b->pitch, b->map + (size_t)b->pitch * b->rows, b->pitch, w, h, ten);
    cpu_access(b->fd, false, false);
    return x;
}

/* The bytes right of the picture in every row, the luma rows below it and the chroma rows below it must still be
   the fill value: a driver that wrote at its own pitch or height would have run over them. */
static bool buf_padding_intact(const Buf *b, int w, int h, bool ten) {
    size_t row = (size_t)w * (ten ? 2 : 1);
    const uint8_t *uv = b->map + (size_t)b->pitch * b->rows;
    bool intact = true;
    cpu_access(b->fd, true, false);
    for (uint32_t r = 0; r < b->rows && intact; r++)
        for (size_t x = r < (uint32_t)h ? row : 0; x < b->pitch; x++)
            if (b->map[(size_t)r * b->pitch + x] != SENTINEL) { intact = false; break; }
    for (uint32_t r = 0; r < b->rows / 2 && intact; r++)
        for (size_t x = r < (uint32_t)h / 2 ? row : 0; x < b->pitch; x++)
            if (uv[(size_t)r * b->pitch + x] != SENTINEL) { intact = false; break; }
    cpu_access(b->fd, false, false);
    return intact;
}

/* ── VA helpers ──────────────────────────────────────────────────────────── */
static void attr_mem(VASurfaceAttrib *a, uint32_t type, void *desc) {
    a[0].type = VASurfaceAttribMemoryType; a[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[0].value.type = VAGenericValueTypeInteger; a[0].value.value.i = (int)type;
    a[1].type = VASurfaceAttribExternalBufferDescriptor; a[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[1].value.type = VAGenericValueTypePointer; a[1].value.value.p = desc;
}

static void fill_prime2(VADRMPRIMESurfaceDescriptor *d, const Buf *b, int w, int h, bool ten, bool composed) {
    memset(d, 0, sizeof *d);
    d->fourcc = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    d->width = (uint32_t)w; d->height = (uint32_t)h;
    d->num_objects = 1;
    d->objects[0].fd = b->fd; d->objects[0].size = (uint32_t)b->stated; d->objects[0].drm_format_modifier = 0;
    if (composed) {
        d->num_layers = 1;
        d->layers[0].drm_format = ten ? DRM_P010 : DRM_NV12;
        d->layers[0].num_planes = 2;
        d->layers[0].pitch[0] = b->pitch; d->layers[0].offset[0] = 0;
        d->layers[0].pitch[1] = b->pitch; d->layers[0].offset[1] = b->pitch * b->rows;
    } else {
        d->num_layers = 2;
        d->layers[0].drm_format = ten ? DRM_R16 : DRM_R8;       d->layers[0].num_planes = 1;
        d->layers[0].pitch[0] = b->pitch; d->layers[0].offset[0] = 0;
        d->layers[1].drm_format = ten ? DRM_GR1616 : DRM_GR88;  d->layers[1].num_planes = 1;
        d->layers[1].pitch[0] = b->pitch; d->layers[1].offset[0] = b->pitch * b->rows;
    }
}

static VAStatus import_prime2(VADisplay dpy, const VADRMPRIMESurfaceDescriptor *d, int w, int h, bool ten, VASurfaceID *sid, unsigned n) {
    VASurfaceAttrib a[2];
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, (void *)d);
    return vaCreateSurfaces(dpy, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, (unsigned)w, (unsigned)h, sid, n, a, 2);
}

static void fill_extbuf(VASurfaceAttribExternalBuffers *e, uintptr_t *fds, const Buf *b, unsigned n, int w, int h, bool ten) {
    memset(e, 0, sizeof *e);
    e->pixel_format = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    e->width = (uint32_t)w; e->height = (uint32_t)h;
    e->data_size = (uint32_t)b[0].stated;
    e->num_planes = 2;
    e->pitches[0] = e->pitches[1] = b[0].pitch;
    e->offsets[0] = 0; e->offsets[1] = b[0].pitch * b[0].rows;
    for (unsigned i = 0; i < n; i++) fds[i] = (uintptr_t)b[i].fd;
    e->buffers = fds; e->num_buffers = n;
}

static VAStatus import_extbuf(VADisplay dpy, VASurfaceAttribExternalBuffers *e, int w, int h, bool ten, VASurfaceID *sid, unsigned n) {
    VASurfaceAttrib a[2];
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME, e);
    return vaCreateSurfaces(dpy, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, (unsigned)w, (unsigned)h, sid, n, a, 2);
}

static VAProfile clip_profile(const Clip *c) {
    return c->fourcc == FOURCC('V','P','8','0') ? VAProfileVP8Version0_3 : c->ten ? VAProfileVP9Profile2 : VAProfileVP9Profile0;
}

static int ctx_open(VADisplay dpy, VAProfile prof, int w, int h, VASurfaceID *sid, int n, VAConfigID *cfg, VAContextID *ctx) {
    VAStatus st = vaCreateConfig(dpy, prof, VAEntrypointVLD, NULL, 0, cfg);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateConfig(profile %d): %s\n", (int)prof, vaErrorStr(st)); return -1; }
    st = vaCreateContext(dpy, *cfg, w, h, VA_PROGRESSIVE, sid, n, ctx);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateContext: %s\n", vaErrorStr(st)); vaDestroyConfig(dpy, *cfg); return -1; }
    return 0;
}

static void ctx_close(VADisplay dpy, VAConfigID cfg, VAContextID ctx) { vaDestroyContext(dpy, ctx); vaDestroyConfig(dpy, cfg); }

/* One picture of the clip into a surface, up to and including vaEndPicture; no sync.  Returns the first status that
   is not success. */
static VAStatus decode_one(VADisplay dpy, VAContextID ctx, const Clip *c, int i, VASurfaceID sid) {
    VABufferID buf = VA_INVALID_ID;
    VAStatus st = vaBeginPicture(dpy, ctx, sid);
    if (st == VA_STATUS_SUCCESS) st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType, c->size[i], 1, c->data[i], &buf);
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, ctx, &buf, 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy, ctx);
    if (buf != VA_INVALID_ID) vaDestroyBuffer(dpy, buf);
    return st;
}

/* Wait until the picture is in the surface WITHOUT vaSyncSurface, as a client does that only composites its buffer
   when the picture is due: vaQuerySurfaceStatus, up to three seconds. */
static bool wait_ready(VADisplay dpy, VASurfaceID sid) {
    for (int i = 0; i < 1500; i++) {
        VASurfaceStatus stt = VASurfaceRendering;
        if (vaQuerySurfaceStatus(dpy, sid, &stt) == VA_STATUS_SUCCESS && stt == VASurfaceReady) return true;
        struct timespec ts = { 0, 2000000 }; nanosleep(&ts, NULL);
    }
    return false;
}

/* Decode the clip's pictures, picture i into surface i, in a context of its own. */
static int decode_clip(VADisplay dpy, const Clip *c, VASurfaceID *sid) {
    VAConfigID cfg; VAContextID ctx;
    if (ctx_open(dpy, clip_profile(c), c->w, c->h, sid, c->n, &cfg, &ctx)) return -1;
    int rc = 0;
    for (int i = 0; i < c->n && rc == 0; i++) {
        VAStatus st = decode_one(dpy, ctx, c, i, sid[i]);
        if (st != VA_STATUS_SUCCESS) { printf("  decode of %s frame %d: %s\n", c->path, i, vaErrorStr(st)); rc = -1; }
        else if ((st = vaSyncSurface(dpy, sid[i])) != VA_STATUS_SUCCESS) { printf("  vaSyncSurface(%s frame %d): %s\n", c->path, i, vaErrorStr(st)); rc = -1; }
    }
    ctx_close(dpy, cfg, ctx);
    return rc;
}

/* Does this surface export this buffer, with this layout?  Uses the driver's own reference to the buffer. */
static bool exports_buf(VADisplay dpy, VASurfaceID sid, const Buf *b) {
    VADRMPRIMESurfaceDescriptor e; struct stat st;
    memset(&e, 0, sizeof e);
    if (vaExportSurfaceHandle(dpy, sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                              VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &e) != VA_STATUS_SUCCESS) return false;
    bool same = e.num_objects == 1 && fstat(e.objects[0].fd, &st) == 0 && st.st_ino == b->ino &&
                e.num_layers == 2 && e.layers[0].pitch[0] == b->pitch && e.layers[0].offset[0] == 0 &&
                e.layers[1].pitch[0] == b->pitch && e.layers[1].offset[0] == b->pitch * b->rows;
    for (unsigned k = 0; k < e.num_objects; k++) close(e.objects[k].fd);
    return same;
}

/* The picture of an ordinary surface, read through an export of it. */
static int hash_exported(VADisplay dpy, VASurfaceID sid, int w, int h, bool ten, uint64_t *out) {
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d);
    VAStatus st = vaExportSurfaceHandle(dpy, sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d);
    if (st != VA_STATUS_SUCCESS) { printf("  vaExportSurfaceHandle: %s\n", vaErrorStr(st)); return -1; }
    int rc = -1;
    if (d.num_objects == 1 && d.num_layers == 2) {
        size_t need = (size_t)d.layers[1].offset[0] + (size_t)d.layers[1].pitch[0] * (size_t)(h / 2);
        uint8_t *m = mmap(NULL, need, PROT_READ, MAP_SHARED, d.objects[0].fd, 0);
        if (m != MAP_FAILED) {
            cpu_access(d.objects[0].fd, true, false);
            *out = hash_planes(m + d.layers[0].offset[0], d.layers[0].pitch[0], m + d.layers[1].offset[0], d.layers[1].pitch[0], w, h, ten);
            cpu_access(d.objects[0].fd, false, false);
            munmap(m, need);
            rc = 0;
        } else printf("  mmap of the exported surface failed: %s\n", strerror(errno));
    } else printf("  unexpected export: %u objects, %u layers\n", d.num_objects, d.num_layers);
    for (unsigned i = 0; i < d.num_objects; i++) close(d.objects[i].fd);
    return rc;
}

static int reference(VADisplay dpy, Clip *c) {
    VASurfaceID sid[MAX_PICS];
    VASurfaceAttrib a = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                          .value = { .type = VAGenericValueTypeInteger, .value.i = (int)(c->ten ? VA_FOURCC_P010 : VA_FOURCC_NV12) } };
    VAStatus st = vaCreateSurfaces(dpy, c->ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, c->w, c->h, sid, c->n, &a, 1);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateSurfaces: %s\n", vaErrorStr(st)); return -1; }
    int rc = decode_clip(dpy, c, sid);
    for (int i = 0; i < c->n && rc == 0; i++) rc = hash_exported(dpy, sid[i], c->w, c->h, c->ten, &c->ref[i]);
    for (int i = 0; i < c->n && rc == 0; i++) rc = hash_exported(dpy, sid[i], c->w, (c->h / 2) & ~1, c->ten, &c->top[i]);
    vaDestroySurfaces(dpy, sid, c->n);
    if (rc == 0) for (int i = 1; i < c->n; i++) if (c->ref[i] != c->ref[0]) return 0;
    if (rc == 0) { printf("  every picture of %s hashes the same: the clip does not move, or nothing was decoded\n", c->path); rc = -1; }
    return rc;
}

/* ── the stages ──────────────────────────────────────────────────────────── */

/* import + re-create for a pair of clips of one size and depth */
static void run_pair(VADisplay dpy, Clip *a, Clip *b) {
    int w = a->w, h = a->h; bool ten = a->ten;
    int n = a->n < b->n ? a->n : b->n;
    a->n = b->n = n;
    printf("== reference: %s and %s on ordinary surfaces\n", a->path, b->path);
    if (reference(dpy, a) || reference(dpy, b)) { FAIL("the reference decode did not work; nothing below can be judged"); return; }
    int same = 0;
    for (int i = 0; i < n; i++) same += a->ref[i] == b->ref[i];
    if (same) { FAIL("%d pictures of the two clips are identical; use clips that differ", same); return; }
    OK("%d reference pictures per clip", n);

    /* a layout of the client's own: one 64-sample column and 16 rows more than the driver gives its surfaces */
    uint32_t pitch = (uint32_t)(((w + 63) & ~63) + 64) * (ten ? 2u : 1u), rows = (uint32_t)((h + 15) & ~15) + 16;
    Buf buf[MAX_PICS];
    VASurfaceID sid[MAX_PICS];
    int made = 0;
    for (; made < n; made++) if (buf_make(&buf[made], pitch, rows)) break;
    if (made < n) { FAIL("could not allocate the client buffers"); goto out; }

    printf("== import: %s into %d surfaces made from client dma-bufs (DRM_PRIME_2, pitch %u, chroma at row %u, heap %s)\n",
           a->path, n, pitch, rows, heap_name);
    int ns = 0;
    for (; ns < n; ns++) {
        VADRMPRIMESurfaceDescriptor d;
        fill_prime2(&d, &buf[ns], w, h, ten, (ns & 1) == 0);      /* composed and separate layers in turn */
        VAStatus st = import_prime2(dpy, &d, w, h, ten, &sid[ns], 1);
        if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateSurfaces(DRM_PRIME_2, %s layers) for buffer %d: %s", (ns & 1) ? "separate" : "composed", ns, vaErrorStr(st)); break; }
    }
    if (ns == n) {
        int exp_bad = 0;
        for (int i = 0; i < n; i++) {
            VADRMPRIMESurfaceDescriptor e; struct stat st;
            memset(&e, 0, sizeof e);
            if (vaExportSurfaceHandle(dpy, sid[i], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                      VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &e) != VA_STATUS_SUCCESS) { exp_bad++; continue; }
            bool same_buf = e.num_objects == 1 && fstat(e.objects[0].fd, &st) == 0 && st.st_ino == buf[i].ino;
            bool same_lay = e.num_layers == 2 && e.layers[0].pitch[0] == pitch && e.layers[0].offset[0] == 0 &&
                            e.layers[1].pitch[0] == pitch && e.layers[1].offset[0] == pitch * rows;
            if (!same_buf || !same_lay) {
                exp_bad++;
                printf("  surface %d exports %s, pitch %u, chroma at %u (the client's: pitch %u, chroma at %u)\n", i,
                       same_buf ? "the client's buffer" : "ANOTHER buffer", e.layers[0].pitch[0], e.layers[1].offset[0], pitch, pitch * rows);
            }
            for (unsigned k = 0; k < e.num_objects; k++) close(e.objects[k].fd);
        }
        if (exp_bad) FAIL("%d of %d imported surfaces do not export the client's buffer and layout", exp_bad, n);
        else OK("every imported surface exports the client's own dma-buf with the client's layout");

        if (decode_clip(dpy, a, sid)) FAIL("decode into the imported surfaces failed");
        else {
            int good = 0, untouched = 0, pad = 0;
            for (int i = 0; i < n; i++) {
                good += buf_hash(&buf[i], w, h, ten) == a->ref[i];
                untouched += buf[i].map[0] == SENTINEL && buf[i].map[(size_t)pitch * (h / 2) + (size_t)w / 2] == SENTINEL;
                pad += buf_padding_intact(&buf[i], w, h, ten);
            }
            if (good == n) OK("all %d pictures are in the client's buffers, identical to the reference", n);
            else FAIL("%d of %d client buffers hold the decoded picture (%d still look unwritten: decoded into a private buffer?)", good, n, untouched);
            if (pad == n) OK("the padding of the client's layout is untouched");
            else FAIL("%d of %d client buffers were written outside the picture area", n - pad, n);
        }
    }
    if (ns) vaDestroySurfaces(dpy, sid, ns);
    if (ns < n) goto out;

    printf("== re-create: surfaces destroyed, the same buffers imported again (DRM_PRIME), fds closed, %s decoded\n", b->path);
    VASurfaceAttribExternalBuffers e; uintptr_t fds[MAX_PICS];
    int first = n / 2;                                    /* one buffer per call, as Chromium does; the rest in one call */
    VAStatus st = VA_STATUS_SUCCESS;
    for (ns = 0; ns < first; ns++) {
        fill_extbuf(&e, fds, &buf[ns], 1, w, h, ten);
        if ((st = import_extbuf(dpy, &e, w, h, ten, &sid[ns], 1)) != VA_STATUS_SUCCESS) break;
    }
    if (st == VA_STATUS_SUCCESS) {
        fill_extbuf(&e, fds, &buf[first], (unsigned)(n - first), w, h, ten);
        st = import_extbuf(dpy, &e, w, h, ten, &sid[first], (unsigned)(n - first));
        if (st == VA_STATUS_SUCCESS) ns = n;
    }
    if (st != VA_STATUS_SUCCESS) {                        /* ns surfaces exist */
        FAIL("vaCreateSurfaces(DRM_PRIME) over the same buffers: %s", vaErrorStr(st));
        if (ns) vaDestroySurfaces(dpy, sid, ns);
        goto out;
    }
    /* The descriptors the driver was given are closed before anything is decoded: the surfaces must hold references
       of their own and must not remember the client's fd numbers.  (The client keeps another descriptor, for its
       mapping's cache synchronisation.) */
    for (int i = 0; i < n; i++) { int keep = dup(buf[i].fd); close(buf[i].fd); buf[i].fd = keep; }
    {   /* ...which an export shows: it can only hand out the buffer through a descriptor the driver holds itself */
        int own = 0;
        for (int i = 0; i < n; i++) own += exports_buf(dpy, sid[i], &buf[i]);
        if (own == n) OK("with the client's descriptors closed, every surface still exports its buffer: the driver holds its own");
        else FAIL("with the client's descriptors closed, %d of %d surfaces no longer export their buffer", n - own, n);
    }
    uint64_t after[MAX_PICS];
    bool decoded2 = decode_clip(dpy, b, sid) == 0;
    if (!decoded2) FAIL("decode of the second clip into the re-imported surfaces failed");
    else {
        int good = 0, stale = 0, pad = 0;
        for (int i = 0; i < n; i++) {
            after[i] = buf_hash(&buf[i], w, h, ten);
            good += after[i] == b->ref[i]; stale += after[i] == a->ref[i];
            pad += buf_padding_intact(&buf[i], w, h, ten);
        }
        if (good == n) OK("all %d client buffers now hold the second clip", n);
        else FAIL("%d of %d client buffers hold the second clip; %d still hold the FIRST clip's picture (the stale-picture bug)", good, n, stale);
        if (pad == n) OK("the padding is untouched after the second decoder too");
        else FAIL("%d of %d client buffers were written outside the picture area by the second decoder", n - pad, n);
    }
    vaDestroySurfaces(dpy, sid, n);
    if (decoded2) {
        int kept = 0;
        for (int i = 0; i < n; i++) kept += buf_hash(&buf[i], w, h, ten) == after[i] && buf_padding_intact(&buf[i], w, h, ten);
        if (kept == n) OK("surfaces destroyed: the client's buffers are still mapped and hold what they held");
        else FAIL("after vaDestroySurfaces %d of %d client buffers changed", n - kept, n);
    }
out:
    for (int i = 0; i < made; i++) buf_free(&buf[i]);
}

/* ── Chromium 160's clear ────────────────────────────────────────────────── */
/* From version 160 on Chromium clears every surface it allocates or imports for a decoder, before the first picture
   goes into it, with a video processing blit from a 16x16 surface of zeros (VaapiVideoDecoder::ClearVASurfaceWithVpp;
   the calls below are VaapiWrapper::BlitSurface's).  Where the driver offers the entrypoint the pool stage does the
   same, so the pictures it checks were decoded into cleared surfaces; elsewhere the stage runs as it always did.
   tests/va-vpp.c checks the blit itself. */
static struct { bool on; VAConfigID cfg; VAContextID ctx; VASurfaceID zero; VABufferID buf; } vpp;

static void vpp_close(VADisplay dpy) {
    if (!vpp.on) return;
    if (vpp.buf != VA_INVALID_ID) vaDestroyBuffer(dpy, vpp.buf);
    vaDestroyContext(dpy, vpp.ctx);
    vaDestroySurfaces(dpy, &vpp.zero, 1);
    vaDestroyConfig(dpy, vpp.cfg);
    vpp.on = false;
}
/* true = the driver offers video processing and the clear surface is ready */
static bool vpp_open(VADisplay dpy) {
    VAEntrypoint ep[16]; int nep = 0;
    VASurfaceAttrib hint = { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                             .value = { .type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_VPP_READ } };
    VAImage img; void *m = NULL;
    vpp.on = false; vpp.buf = VA_INVALID_ID;
    if (vaQueryConfigEntrypoints(dpy, VAProfileNone, ep, &nep) != VA_STATUS_SUCCESS || nep < 1 || ep[0] != VAEntrypointVideoProc) return false;
    if (vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &vpp.cfg) != VA_STATUS_SUCCESS) return false;
    if (vaCreateContext(dpy, vpp.cfg, 0, 0, 0, NULL, 0, &vpp.ctx) != VA_STATUS_SUCCESS) { vaDestroyConfig(dpy, vpp.cfg); return false; }
    if (vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 16, 16, &vpp.zero, 1, &hint, 1) != VA_STATUS_SUCCESS) {
        vaDestroyContext(dpy, vpp.ctx); vaDestroyConfig(dpy, vpp.cfg); return false;
    }
    vpp.on = true;                                        /* from here vpp_close() undoes it */
    if (vaDeriveImage(dpy, vpp.zero, &img) != VA_STATUS_SUCCESS) { vpp_close(dpy); return false; }
    if (img.format.fourcc != VA_FOURCC_NV12 || vaMapBuffer(dpy, img.buf, &m) != VA_STATUS_SUCCESS || !m) {
        vaDestroyImage(dpy, img.image_id); vpp_close(dpy); return false;
    }
    for (int y = 0; y < 16; y++) memset((uint8_t *)m + img.offsets[0] + (size_t)y * img.pitches[0], 0, 16);
    for (int y = 0; y < 8; y++)  memset((uint8_t *)m + img.offsets[1] + (size_t)y * img.pitches[1], 0, 16);
    vaUnmapBuffer(dpy, img.buf);
    vaDestroyImage(dpy, img.image_id);
    if (vaSyncSurface(dpy, vpp.zero) != VA_STATUS_SUCCESS) { vpp_close(dpy); return false; }
    return true;
}
/* One clear: the pipeline buffer is made once and mapped again for each blit; the two rectangles it points to are
   on this function's stack, as they are on BlitSurface's.  The status of the first call that fails. */
static VAStatus vpp_clear(VADisplay dpy, VASurfaceID sid, int w, int h) {
    VAStatus st;
    VARectangle in = { 0, 0, 16, 16 }, out = { 0, 0, (uint16_t)w, (uint16_t)h };
    void *m = NULL;
    if (vpp.buf == VA_INVALID_ID) {
        st = vaCreateBuffer(dpy, vpp.ctx, VAProcPipelineParameterBufferType, sizeof(VAProcPipelineParameterBuffer), 1, NULL, &vpp.buf);
        if (st != VA_STATUS_SUCCESS) { vpp.buf = VA_INVALID_ID; return st; }
    }
    if ((st = vaMapBuffer(dpy, vpp.buf, &m)) != VA_STATUS_SUCCESS) return st;
    VAProcPipelineParameterBuffer *p = m;
    memset(p, 0, sizeof *p);
    p->surface = vpp.zero;
    p->surface_region = &in;
    p->surface_color_standard = VAProcColorStandardNone;
    p->output_region = &out;
    p->output_background_color = 0xff000000;
    p->output_color_standard = VAProcColorStandardNone;
    p->filter_flags = VA_FILTER_SCALING_DEFAULT;
    p->rotation_state = VA_ROTATION_NONE;
    vaUnmapBuffer(dpy, vpp.buf);
    if ((st = vaBeginPicture(dpy, vpp.ctx, sid)) != VA_STATUS_SUCCESS) return st;
    if ((st = vaRenderPicture(dpy, vpp.ctx, &vpp.buf, 1)) != VA_STATUS_SUCCESS) return st;
    if ((st = vaEndPicture(dpy, vpp.ctx)) != VA_STATUS_SUCCESS) return st;
    return vaSyncSurface(dpy, sid);
}
/* Is the picture in this buffer all zero? */
static bool buf_picture_zero(const Buf *b, int w, int h, bool ten) {
    size_t row = (size_t)w * (ten ? 2 : 1);
    bool zero = true;
    cpu_access(b->fd, true, false);
    for (int y = 0; y < h + h / 2 && zero; y++) {
        const uint8_t *r = y < h ? b->map + (size_t)y * b->pitch : b->map + (size_t)b->pitch * b->rows + (size_t)(y - h) * b->pitch;
        for (size_t x = 0; x < row; x++) if (r[x]) { zero = false; break; }
    }
    cpu_access(b->fd, false, false);
    return zero;
}

/* A driver-allocated surface the way Chromium makes one for its frame pool: one surface per call, the usage hint as
   the only attribute, then vaSyncSurface and vaExportSurfaceHandle before anything is decoded into it, and from
   Chromium 160 on the clear (where the driver offers video processing).  The export is mapped read-only: it is what
   Chromium's compositor would sample. */
static int pool_frame(VADisplay dpy, int w, int h, bool ten, VASurfaceID *sid, Buf *p) {
    VASurfaceAttrib hint = { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                             .value = { .type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER } };
    if (vpp.on) hint.value.value.i |= VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE;       /* Chromium 160 adds it */
    VADRMPRIMESurfaceDescriptor d; struct stat sb;
    memset(&d, 0, sizeof d); memset(p, 0, sizeof *p); p->fd = -1;
    if (vaCreateSurfaces(dpy, ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, w, h, sid, 1, &hint, 1) != VA_STATUS_SUCCESS) return -1;
    if (vaSyncSurface(dpy, *sid) != VA_STATUS_SUCCESS ||
        vaExportSurfaceHandle(dpy, *sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                              VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d) != VA_STATUS_SUCCESS) {
        vaDestroySurfaces(dpy, sid, 1); return -1;
    }
    p->fd = d.objects[0].fd;
    for (unsigned k = 1; k < d.num_objects; k++) close(d.objects[k].fd);
    off_t end = lseek(p->fd, 0, SEEK_END);
    p->size = end > 0 ? (size_t)end : d.objects[0].size;
    p->stated = p->size;
    p->pitch = d.layers[0].pitch[0];
    p->rows = p->pitch ? d.layers[1].offset[0] / p->pitch : 0;
    if (fstat(p->fd, &sb) == 0) p->ino = sb.st_ino;
    p->map = mmap(NULL, p->size, PROT_READ, MAP_SHARED, p->fd, 0);
    if (p->map == MAP_FAILED) p->map = NULL;
    if (d.num_objects != 1 || d.num_layers != 2 || !p->map || p->rows < (uint32_t)h) { buf_free(p); vaDestroySurfaces(dpy, sid, 1); return -1; }
    if (vpp.on) {
        VAStatus st = vpp_clear(dpy, *sid, w, h);
        if (st != VA_STATUS_SUCCESS) {
            FAIL("the clear of a new pooled surface failed: %s (Chromium 160: \"Failed to clear VASurface with VPP\")", vaErrorStr(st));
            buf_free(p); vaDestroySurfaces(dpy, sid, 1); return -1;
        }
    }
    return 0;
}

/* The Chromium sequence itself, with the driver's own buffers: a pool of driver-allocated, exported surfaces, the
   first clip decoded and seen through those exports; then context and surfaces destroyed, the pooled dma-bufs
   imported again as new surfaces, one vaCreateSurfaces(DRM_PRIME) call each, and the second clip decoded by a new
   context.  As on the board, one frame of the second decoder is a NEW driver-allocated surface (the pool grew by
   one), so imported and driver-allocated surfaces serve one context.  Every frame must show the second clip. */
static void run_pool(VADisplay dpy, Clip *a, Clip *b) {
    int w = a->w, h = a->h, n = a->n; bool ten = a->ten;
    printf("== pool: driver-allocated surfaces exported, %s decoded; destroyed, the exports imported again, %s decoded\n", a->path, b->path);
    VASurfaceID sid[MAX_PICS];
    Buf pool[MAX_PICS], extra;
    VAStatus st;
    int got = 0, good = 0, cleared = 0;
    bool clear_failed = false;
    memset(&extra, 0, sizeof extra); extra.fd = -1;
    if (vpp_open(dpy)) printf("  the driver offers video processing: every pooled surface is cleared before decoding, as Chromium 160 does\n");
    else note_not_run("the Chromium 160 clear of pooled surfaces (the driver offers no video processing to this program: RKVA_VPP=1)");
    for (; got < n; got++) if (pool_frame(dpy, w, h, ten, &sid[got], &pool[got])) break;
    if (got < n) { FAIL("could not allocate, export and map surface %d of %d", got + 1, n); if (got) vaDestroySurfaces(dpy, sid, got); goto out; }
    /* the driver's own layout: the re-import below has to find the chroma plane at pitch x rows, not pitch x height */
    if (pool[0].rows > (uint32_t)h) printf("  the driver lays a %dx%d surface out with pitch %u and %u rows before the chroma plane\n", w, h, pool[0].pitch, pool[0].rows);
    else note_not_run("a size whose driver layout has more rows than the picture, such as 1920x1080 (this clip's has not)");
    if (decode_clip(dpy, a, sid)) { FAIL("decode of the first clip failed"); vaDestroySurfaces(dpy, sid, n); goto out; }
    for (int i = 0; i < n; i++) good += buf_hash(&pool[i], w, h, ten) == a->ref[i];
    if (good == n) OK("the %d exported buffers show the first clip", n);
    else FAIL("%d of %d exported buffers show the first clip", good, n);
    for (int i = 0; i < n; i++) vaDestroySurfaces(dpy, &sid[i], 1);          /* one by one, as Chromium does */

    int ns = 0;
    for (; ns < n - 1; ns++) {                            /* one buffer per call, the descriptor Chromium fills */
        VASurfaceAttribExternalBuffers e; uintptr_t fd1;
        fill_extbuf(&e, &fd1, &pool[ns], 1, w, h, ten);
        e.data_size = (uint32_t)pool[ns].size;            /* Chromium states the file's size */
        st = import_extbuf(dpy, &e, w, h, ten, &sid[ns], 1);
        if (st != VA_STATUS_SUCCESS) { FAIL("vaCreateSurfaces(DRM_PRIME) over exported buffer %d: %s", ns, vaErrorStr(st)); break; }
        if (vpp.on) {                                     /* the buffer still shows the first clip: the clear must take it away */
            st = vpp_clear(dpy, sid[ns], w, h);
            if (st != VA_STATUS_SUCCESS) {
                FAIL("the clear of re-imported buffer %d failed: %s (Chromium 160: \"Failed to clear VASurface with VPP\")", ns, vaErrorStr(st));
                clear_failed = true; ns++; break;             /* the surface exists: it is destroyed with the others below */
            }
            cleared += buf_picture_zero(&pool[ns], w, h, ten);
        }
    }
    if (vpp.on && !clear_failed && ns == n - 1) {
        if (cleared == n - 1) OK("the %d re-imported buffers are zero after their clear", n - 1);
        else FAIL("%d of %d re-imported buffers are zero after their clear", cleared, n - 1);
    }
    if (ns == n - 1 && !clear_failed) {
        if (pool_frame(dpy, w, h, ten, &sid[n - 1], &extra)) FAIL("could not add a driver-allocated surface next to the imported ones");
        else ns = n;
    }
    if (ns == n) {
        if (decode_clip(dpy, b, sid)) FAIL("decode of the second clip into the re-imported pool failed");
        else {
            int stale = 0; good = 0;
            for (int i = 0; i < n - 1; i++) {
                uint64_t x = buf_hash(&pool[i], w, h, ten);
                good += x == b->ref[i]; stale += x == a->ref[i];
            }
            if (good == n - 1) OK("the %d re-imported buffers now show the second clip", n - 1);
            else FAIL("%d of %d re-imported buffers show the second clip; %d still show the FIRST clip (the stale-picture bug)", good, n - 1, stale);
            if (buf_hash(&extra, w, h, ten) == b->ref[n - 1]) OK("the driver-allocated surface in the same context shows its picture too");
            else FAIL("the driver-allocated surface next to the imported ones does not show its picture");
        }
    }
    for (int i = 0; i < ns; i++) vaDestroySurfaces(dpy, &sid[i], 1);
out:
    vpp_close(dpy);
    for (int i = 0; i < got; i++) buf_free(&pool[i]);
    buf_free(&extra);
}

/* A client buffer whose descriptor states LESS than the buffer has.  What lies beyond the stated size is still this
   test's memory, so a driver that writes past the stated end changes bytes the test can see instead of faulting
   somewhere in its own mapping. */
static int buf_make_stated(Buf *b, uint32_t pitch, uint32_t rows, uint32_t real_rows, uint32_t uv_rows_stated) {
    if (buf_make(b, pitch, real_rows)) return -1;
    b->rows = rows;
    b->stated = (size_t)pitch * rows + (size_t)pitch * uv_rows_stated;
    return 0;
}

static bool buf_untouched(const Buf *b) {
    bool same = true;
    cpu_access(b->fd, true, false);
    for (size_t i = 0; i < b->size && same; i++) same = b->map[i] == SENTINEL;
    cpu_access(b->fd, false, false);
    return same;
}

/* width and height the surface gives for itself in an export */
static bool export_size(VADisplay dpy, VASurfaceID sid, uint32_t *w, uint32_t *h) {
    VADRMPRIMESurfaceDescriptor e;
    memset(&e, 0, sizeof e);
    if (vaExportSurfaceHandle(dpy, sid, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                              VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &e) != VA_STATUS_SUCCESS) return false;
    for (unsigned k = 0; k < e.num_objects; k++) close(e.objects[k].fd);
    *w = e.width; *h = e.height;
    return true;
}

/* The two guards between a client's description and a write outside its buffer.  Neither is on Chromium's path (its
   pooled frames are full-size and of the stream's depth); they are what makes the rest of the import safe.
     crop    the buffer has room for a picture half as high as the clip's (its chroma plane is short), the decoder
             delivers the whole picture: only what fits may be written
     depth   the buffer is of the other bit depth than the stream: nothing may be written, vaEndPicture must refuse
             the picture when the client's own parameters name the depth, vaSyncSurface must report an error when
             they do not, and the surface must go on describing itself as it was created */
static void run_guards(VADisplay dpy, const Clip *a) {
    int w = a->w, h = a->h, sh = (h / 2) & ~1; bool ten = a->ten;
    uint32_t rows = (uint32_t)((h + 15) & ~15) + 16;
    VASurfaceID sid; VAConfigID cfg; VAContextID ctx; VAStatus st;
    VADRMPRIMESurfaceDescriptor d; Buf b;

    printf("== crop: a %dx%d surface whose buffer states %d chroma rows, and the %dx%d pictures of %s\n", w, sh, sh / 2, w, h, a->path);
    uint32_t pitch = (uint32_t)(((w + 63) & ~63) + 64) * (ten ? 2u : 1u);
    if (buf_make_stated(&b, pitch, rows, rows, (uint32_t)sh / 2)) { FAIL("could not allocate the client buffer"); return; }
    fill_prime2(&d, &b, w, sh, ten, true);
    if ((st = import_prime2(dpy, &d, w, sh, ten, &sid, 1)) != VA_STATUS_SUCCESS) FAIL("import: %s", vaErrorStr(st));
    else {
        if (ctx_open(dpy, clip_profile(a), w, h, &sid, 1, &cfg, &ctx)) FAIL("no decoder");
        else {
            st = decode_one(dpy, ctx, a, 0, sid);
            if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, sid);
            ctx_close(dpy, cfg, ctx);
            if (st != VA_STATUS_SUCCESS) FAIL("decode into the short buffer: %s", vaErrorStr(st));
            else {
                if (buf_hash(&b, w, sh, ten) == a->top[0]) OK("the top %d rows of the picture are in the buffer", sh);
                else FAIL("the buffer does not hold the top %d rows of the picture", sh);
                if (buf_padding_intact(&b, w, sh, ten)) OK("nothing was written below row %d or past the %zu bytes the descriptor states", sh, b.stated);
                else FAIL("the driver wrote more rows than the buffer was said to have (past byte %zu, or below luma row %d)", b.stated, sh);
            }
        }
        vaDestroySurfaces(dpy, &sid, 1);
    }
    buf_free(&b);

    bool sten = !ten;                                     /* the surface: the other depth than the stream */
    uint32_t spitch = (uint32_t)(((w + 63) & ~63) + 64) * (sten ? 2u : 1u);
    printf("== depth: a %dx%d %s surface and the %s pictures of %s\n", w, sh, sten ? "P010" : "NV12", ten ? "10-bit" : "8-bit", a->path);
    /* real size: three times the layout's luma plane, room for a picture of either depth written at either pitch */
    if (buf_make_stated(&b, spitch, rows, rows * 2, rows / 2)) { FAIL("could not allocate the client buffer"); return; }
    fill_prime2(&d, &b, w, sh, sten, true);
    if ((st = import_prime2(dpy, &d, w, sh, sten, &sid, 1)) != VA_STATUS_SUCCESS) { FAIL("import: %s", vaErrorStr(st)); buf_free(&b); return; }
    for (int lying = 0; lying < 2; lying++) {
        /* honest: the context has the stream's profile, so the client's own parameters name the depth.
           lying:  the context is opened with the profile of the surface's depth and fed the same stream: the driver
                   learns the depth only from the decoded picture. */
        VAProfile prof = clip_profile(a);
        if (lying) {
            if (a->fourcc != FOURCC('V','P','9','0')) { note_not_run("the depth guard of the copy (needs a VP9 first clip)"); break; }
            prof = ten ? VAProfileVP9Profile0 : VAProfileVP9Profile2;
        }
        if (ctx_open(dpy, prof, w, h, &sid, 1, &cfg, &ctx)) {
            if (lying) note_not_run("the depth guard of the copy (the driver gives no decoder for the other VP9 profile)");
            else FAIL("no decoder for profile %d", (int)prof);
            continue;
        }
        st = decode_one(dpy, ctx, a, 0, sid);
        VAStatus sy = vaSyncSurface(dpy, sid);
        ctx_close(dpy, cfg, ctx);
        if (!lying) {
            if (st == E_FORMAT_) OK("announced depth: vaEndPicture refuses the picture (%s)", vaErrorStr(st));
            else FAIL("announced depth: vaEndPicture returned \"%s\" for a picture of the other depth, expected \"%s\"", vaErrorStr(st), vaErrorStr(E_FORMAT_));
        } else if (st != VA_STATUS_SUCCESS) FAIL("unannounced depth: the picture was not accepted for decoding (%s), the copy's guard was not reached", vaErrorStr(st));
        if (sy != VA_STATUS_SUCCESS) OK("%s depth: vaSyncSurface reports an error (%s)", lying ? "unannounced" : "announced", vaErrorStr(sy));
        else FAIL("%s depth: vaSyncSurface says success for a picture that cannot be in the buffer", lying ? "unannounced" : "announced");
        if (buf_untouched(&b)) OK("%s depth: not one byte of the client's buffer was written", lying ? "unannounced" : "announced");
        else FAIL("%s depth: the driver wrote a picture of the other depth into the client's buffer", lying ? "unannounced" : "announced");
        uint32_t ew = 0, eh = 0;
        if (export_size(dpy, sid, &ew, &eh) && ew == (uint32_t)w && eh == (uint32_t)sh && exports_buf(dpy, sid, &b))
            OK("%s depth: the surface still describes itself as %dx%d with the client's layout", lying ? "unannounced" : "announced", w, sh);
        else FAIL("%s depth: the surface now describes itself as %ux%u (created %dx%d), or with another layout", lying ? "unannounced" : "announced", ew, eh, w, sh);
    }
    vaDestroySurfaces(dpy, &sid, 1);
    buf_free(&b);
}

/* Things a client does with imported surfaces besides decoding into them and syncing:
     no sync     sync and export a surface after each of 40 decodes into it (what turns the driver's zero-copy on
                 for the decoder: ZC_PROOF + 1 = 33 pictures in a row, each exported and synced; two exports were
                 enough up to 5.0.0), then decode into another imported surface and read its buffer without
                 vaSyncSurface: the picture must have been copied into the client's buffer, not kept in the decoder's
     pending     destroy the decoder and the surfaces while pictures are still being decoded
     id reuse    keep a surface with a finished picture past its decoder, create the next decoder (which gets the same
                 context id back from this driver), and use the old surface */
static void run_lifetime(VADisplay dpy, const Clip *a) {
    int w = a->w, h = a->h; bool ten = a->ten;
    uint32_t pitch = (uint32_t)(((w + 63) & ~63) + 64) * (ten ? 2u : 1u), rows = (uint32_t)((h + 15) & ~15) + 16;
    Buf b[3]; VASurfaceID sid[3]; VAConfigID cfg; VAContextID ctx; VAStatus st = VA_STATUS_SUCCESS;
    VASurfaceAttribExternalBuffers e; uintptr_t fd1;
    int made = 0, ns = 0;
    if (a->n < 3) { note_not_run("the no-sync, pending and id-reuse stages (the clip has fewer than three frames)"); return; }
    for (; made < 3; made++) if (buf_make(&b[made], pitch, rows)) break;
    if (made < 3) { FAIL("could not allocate the client buffers"); goto out; }
#define IMPORT3(count) do { for (ns = 0; ns < (count); ns++) { fill_extbuf(&e, &fd1, &b[ns], 1, w, h, ten); \
        if ((st = import_extbuf(dpy, &e, w, h, ten, &sid[ns], 1)) != VA_STATUS_SUCCESS) break; } } while (0)

    printf("== no sync: imported surfaces, one synced and exported after each of 40 decodes, the next read without vaSyncSurface\n");
    IMPORT3(3);
    if (ns < 3) FAIL("import: %s", vaErrorStr(st));
    else if (ctx_open(dpy, clip_profile(a), w, h, sid, 3, &cfg, &ctx)) FAIL("no decoder");
    else {
        bool ok = true;
        for (int i = 0; i < 40 && ok; i++) {              /* pictures 0, 1, 0, 1, ... all into surface 0, each synced and exported */
            st = decode_one(dpy, ctx, a, i % 2, sid[0]);
            if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, sid[0]);
            ok = st == VA_STATUS_SUCCESS && exports_buf(dpy, sid[0], &b[0]);
        }
        if (!ok) FAIL("decode, sync and export of surface 0 failed (%s)", vaErrorStr(st));
        else if (buf_hash(&b[0], w, h, ten) != a->ref[1]) FAIL("surface 0's buffer does not hold the last picture decoded into it");
        else if ((st = decode_one(dpy, ctx, a, 2, sid[1])) != VA_STATUS_SUCCESS) FAIL("decode of the third picture: %s", vaErrorStr(st));
        else if (!wait_ready(dpy, sid[1])) FAIL("the third picture was not ready after three seconds");
        else {
            if (buf_hash(&b[1], w, h, ten) == a->ref[2]) OK("without a sync, the picture is in the client's buffer as soon as the surface is ready");
            else FAIL("the surface is ready but the client's buffer does not hold the picture (kept in the decoder's buffer instead of copied?)");
            if (exports_buf(dpy, sid[1], &b[1])) OK("and the surface exports the client's buffer, not the decoder's");
            else FAIL("the surface exports another buffer than the client's after the decode");
        }
        ctx_close(dpy, cfg, ctx);
    }
    if (ns) for (int i = 0; i < ns; i++) vaDestroySurfaces(dpy, &sid[i], 1);

    printf("== pending: decoder and surfaces destroyed while pictures are still being decoded, three times\n");
    int f0 = nfds(); bool pend_ok = true;
    for (int round = 0; round < 3 && pend_ok; round++) {
        IMPORT3(2);
        if (ns < 2 || ctx_open(dpy, clip_profile(a), w, h, sid, 2, &cfg, &ctx)) { FAIL("round %d: could not set up (%s)", round + 1, vaErrorStr(st)); pend_ok = false; }
        else {
            for (int i = 0; i < 2; i++) if ((st = decode_one(dpy, ctx, a, i, sid[i])) != VA_STATUS_SUCCESS) { FAIL("round %d: decode: %s", round + 1, vaErrorStr(st)); pend_ok = false; }
            ctx_close(dpy, cfg, ctx);                     /* no vaSyncSurface: the pictures may be anywhere */
        }
        for (int i = 0; i < ns; i++) vaDestroySurfaces(dpy, &sid[i], 1);
    }
    if (pend_ok) {
        int f1 = nfds();
        (void)buf_hash(&b[0], w, h, ten); (void)buf_hash(&b[1], w, h, ten);     /* the client's mappings are still there to read */
        if (f0 < 0 || f1 == f0) OK("torn down three times with pictures pending; %d descriptors open before and after", f1);
        else FAIL("%d descriptors open before the three teardowns, %d after", f0, f1);
    }

    printf("== id reuse: a finished surface kept past its decoder, the next decoder created, the old surface used\n");
    IMPORT3(2);
    if (ns < 2) FAIL("import: %s", vaErrorStr(st));
    else {
        VAContextID old = VA_INVALID_ID;
        bool ok = ctx_open(dpy, clip_profile(a), w, h, &sid[0], 1, &cfg, &ctx) == 0;
        if (ok) {
            st = decode_one(dpy, ctx, a, 0, sid[0]);
            if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, sid[0]);
            old = ctx;
            ctx_close(dpy, cfg, ctx);
            ok = st == VA_STATUS_SUCCESS;
        }
        if (!ok) FAIL("could not decode into the first surface (%s)", vaErrorStr(st));
        else if (ctx_open(dpy, clip_profile(a), w, h, &sid[1], 1, &cfg, &ctx)) FAIL("no second decoder");
        else {
            if (ctx != old) note_not_run("context id reuse (the second decoder got another id than the first)");
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            st = vaSyncSurface(dpy, sid[0]);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long ms = (long)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            if (st == VA_STATUS_SUCCESS && ms < 500 && exports_buf(dpy, sid[0], &b[0]))
                OK("the old surface syncs at once (%ld ms) and exports its buffer while the new decoder exists", ms);
            else FAIL("the old surface: vaSyncSurface \"%s\" after %ld ms, or it no longer exports its buffer", vaErrorStr(st), ms);
            st = decode_one(dpy, ctx, a, 0, sid[1]);
            if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, sid[1]);
            if (st == VA_STATUS_SUCCESS && buf_hash(&b[1], w, h, ten) == a->ref[0] && buf_hash(&b[0], w, h, ten) == a->ref[0])
                OK("the new decoder's picture is in its buffer and the old surface's buffer is unchanged");
            else FAIL("the new decoder's picture is not in its buffer, or the old surface's buffer changed (%s)", vaErrorStr(st));
            ctx_close(dpy, cfg, ctx);
        }
    }
    for (int i = 0; i < ns; i++) vaDestroySurfaces(dpy, &sid[i], 1);
#undef IMPORT3
out:
    for (int i = 0; i < made; i++) buf_free(&b[i]);
}

#define E_PARAM  VA_STATUS_ERROR_INVALID_PARAMETER
#define E_MEM    VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE
#define E_FORMAT VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT
static VASurfaceID rsid[2];              /* where the refusal cases put their surfaces */
static VADisplay   rdpy;

/* The request must be refused, and with this status: a refusal for another reason than the one meant is a different
   check failing. */
static void expect_refusal(const char *what, VAStatus st, VAStatus want, unsigned n) {
    if (st == VA_STATUS_SUCCESS) { FAIL("%s: accepted", what); vaDestroySurfaces(rdpy, rsid, (int)n); }
    else if (st != want) FAIL("%s: refused with \"%s\", expected \"%s\"", what, vaErrorStr(st), vaErrorStr(want));
    else OK("%s: refused (%s)", what, vaErrorStr(st));
}

static void run_rejects(VADisplay dpy) {
    const int w = 640, h = 368;
    const uint32_t pitch = 704, rows = 384;
    printf("== rejects: descriptions the driver cannot honour (%dx%d NV12, heap %s)\n", w, h, heap_name);
    Buf g, g2, small;
    if (buf_make(&g, pitch, rows) || buf_make(&g2, pitch, rows) || buf_make(&small, 64, 32)) { FAIL("could not allocate the test buffers"); return; }
    VADRMPRIMESurfaceDescriptor d; VASurfaceAttribExternalBuffers e; uintptr_t fds[2];
    VASurfaceID *sid = rsid; VASurfaceAttrib a[2]; VAStatus st;
    rdpy = dpy;

    /* the good description first: everything below is this with one thing wrong */
    fill_prime2(&d, &g, w, h, false, true);
    st = import_prime2(dpy, &d, w, h, false, sid, 1);
    if (st != VA_STATUS_SUCCESS) { FAIL("a correct DRM_PRIME_2 import was refused: %s", vaErrorStr(st)); goto out; }
    OK("a correct DRM_PRIME_2 import is accepted");
    vaDestroySurfaces(dpy, sid, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false);
    st = import_extbuf(dpy, &e, w, h, false, sid, 1);
    if (st != VA_STATUS_SUCCESS) FAIL("a correct DRM_PRIME import was refused: %s", vaErrorStr(st));
    else { OK("a correct DRM_PRIME import is accepted"); vaDestroySurfaces(dpy, sid, 1); }
    /* From here on every request is refused or undone: the count of open descriptors must be the same at the end.
       Counted after the two imports above and one driver-allocated surface, by which time the driver and MPP have
       opened whatever they open once (the heap device, for one). */
    if (vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, NULL, 0) == VA_STATUS_SUCCESS) vaDestroySurfaces(dpy, sid, 1);
    int fds_before = nfds();

    fill_prime2(&d, &g, w, h, false, true); d.fourcc = VA_FOURCC('Y','V','1','2');
    expect_refusal("fourcc YV12", import_prime2(dpy, &d, w, h, false, sid, 1), E_FORMAT, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].drm_format = FOURCC('X','R','2','4');
    expect_refusal("NV12 with an XR24 layer", import_prime2(dpy, &d, w, h, false, sid, 1), E_FORMAT, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].drm_format_modifier = 0x0800000000000001ULL;
    expect_refusal("a non-linear format modifier", import_prime2(dpy, &d, w, h, false, sid, 1), E_MEM, 1);
    fill_prime2(&d, &g, w, h, false, false); d.num_objects = 2; d.objects[1] = d.objects[0]; d.objects[1].fd = g2.fd; d.layers[1].object_index[0] = 1;
    expect_refusal("planes in two objects", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.num_layers = 3; d.layers[0].num_planes = 1; d.layers[1] = d.layers[0]; d.layers[2] = d.layers[0];
    expect_refusal("three layers", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].pitch[0] = d.layers[0].pitch[1] = (uint32_t)w - 64;
    expect_refusal("a pitch narrower than the picture", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].pitch[1] = pitch / 2;
    expect_refusal("two different pitches", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[1] += 100;
    expect_refusal("a chroma offset that is not whole rows", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[1] = pitch * (uint32_t)(h - 16);
    expect_refusal("chroma starting inside the luma rows", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[0] = 64;
    expect_refusal("luma not at offset 0", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].size = pitch * rows;
    expect_refusal("a stated size too small for the picture", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = small.fd; d.objects[0].size = 0;
    expect_refusal("a buffer too small for the picture (size not stated)", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = small.fd;
    expect_refusal("a buffer smaller than its description says", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true);
    expect_refusal("two surfaces from one DRM_PRIME_2 descriptor", import_prime2(dpy, &d, w, h, false, sid, 2), E_PARAM, 2);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = -1;
    expect_refusal("fd -1", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);

    int notbuf = memfd_create("va-import-not-a-dmabuf", MFD_CLOEXEC);
    if (notbuf >= 0 && ftruncate(notbuf, (off_t)g.size) == 0) {
        fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = notbuf;
        expect_refusal("a fd that is not a dma-buf (memfd)", import_prime2(dpy, &d, w, h, false, sid, 1), E_MEM, 1);
    } else note_not_run("the not-a-dma-buf refusal (no memfd)");
    if (notbuf >= 0) close(notbuf);

    int ro = heap_alloc(g.size, O_RDONLY | O_CLOEXEC);
    if (ro >= 0) {
        fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = ro;
        expect_refusal("a read-only dma-buf", import_prime2(dpy, &d, w, h, false, sid, 1), E_MEM, 1);
        close(ro);
    } else note_not_run("the read-only dma-buf refusal (this heap gives no read-only descriptor)");

    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, NULL);
    expect_refusal("DRM_PRIME_2 without a descriptor", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 1), E_PARAM, 1);
    fill_prime2(&d, &g, w, h, false, true);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR, &d);
    expect_refusal("memory type USER_PTR", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), E_MEM, 1);

    fill_prime2(&d, &g, w, h, false, true);                   /* an NV12 buffer for a call that asks for 10 bits */
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d);
    expect_refusal("RT format YUV420_10 with an NV12 buffer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420_10, w, h, sid, 1, a, 2), E_FORMAT, 1);
    {
        VASurfaceAttrib a3[3];
        attr_mem(a3, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d);
        a3[2].type = VASurfaceAttribPixelFormat; a3[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
        a3[2].value.type = VAGenericValueTypeInteger; a3[2].value.value.i = (int)VA_FOURCC_P010;
        expect_refusal("a P010 pixel format attribute with an NV12 buffer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a3, 3), E_FORMAT, 1);
    }
    fill_prime2(&d, &g, w, h, false, true); d.width = (uint32_t)w / 2;
    expect_refusal("a descriptor that states a narrower buffer than the surface", import_prime2(dpy, &d, w, h, false, sid, 1), E_PARAM, 1);

    fill_prime2(&d, &g, w, h, false, true);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d); a[0].value.type = VAGenericValueTypePointer; a[0].value.value.p = &d;
    expect_refusal("a memory type attribute that is not an integer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), E_PARAM, 1);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d); a[1].value.type = VAGenericValueTypeInteger; a[1].value.value.i = g.fd;
    expect_refusal("a descriptor attribute that is not a pointer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), E_PARAM, 1);

    /* not an import: the whole mask the driver lists, and no buffer.  The driver allocates, as it always did. */
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, NULL);
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 1);
    if (st != VA_STATUS_SUCCESS) FAIL("memory type VA|DRM_PRIME_2 without a buffer was refused (%s): it must allocate", vaErrorStr(st));
    else { OK("memory type VA|DRM_PRIME_2 without a buffer: allocated by the driver"); vaDestroySurfaces(dpy, sid, 1); }

    fill_extbuf(&e, fds, &g, 1, w, h, false);
    expect_refusal("DRM_PRIME: two surfaces, one buffer", import_extbuf(dpy, &e, w, h, false, sid, 2), E_PARAM, 2);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.pitches[1] = pitch * 2;
    expect_refusal("DRM_PRIME: two different pitches", import_extbuf(dpy, &e, w, h, false, sid, 1), E_PARAM, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.num_planes = 3;
    expect_refusal("DRM_PRIME: three planes", import_extbuf(dpy, &e, w, h, false, sid, 1), E_PARAM, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.pixel_format = VA_FOURCC('I','4','2','0');
    expect_refusal("DRM_PRIME: pixel format I420", import_extbuf(dpy, &e, w, h, false, sid, 1), E_FORMAT, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.flags = VA_SURFACE_EXTBUF_DESC_PROTECTED;
    expect_refusal("DRM_PRIME: protected buffer", import_extbuf(dpy, &e, w, h, false, sid, 1), E_MEM, 1);
    Buf pair[2] = { g, small };                           /* the second buffer is bad: the first surface must be undone */
    fill_extbuf(&e, fds, pair, 2, w, h, false); e.data_size = 0;
    expect_refusal("DRM_PRIME: second of two buffers too small", import_extbuf(dpy, &e, w, h, false, sid, 2), E_PARAM, 2);

    /* refusals must leave nothing behind: the full surface table (128) can still be filled and emptied, twice */
    fill_prime2(&d, &g, w, h, false, true);
    for (int round = 0; round < 2; round++) {
        VASurfaceID many[128]; int k = 0;
        for (; k < 128; k++) if (import_prime2(dpy, &d, w, h, false, &many[k], 1) != VA_STATUS_SUCCESS) break;
        if (k) vaDestroySurfaces(dpy, many, k);
        if (k < 128) { FAIL("only %d of 128 imports of one buffer fitted in round %d: the refusals or the destroys left surfaces behind", k, round + 1); break; }
        if (round == 1) OK("128 surfaces imported and destroyed twice after the refusals: no surface slot left behind");
    }
    {
        int fds_after = nfds();
        if (fds_before < 0) note_not_run("the descriptor count (no /proc/self/fd)");
        else if (fds_after == fds_before) OK("%d descriptors open before the refusals and after them: none left behind", fds_before);
        else FAIL("%d descriptors open before the refusals, %d after: the refusals or the undone surfaces left %d behind", fds_before, fds_after, fds_after - fds_before);
    }
out:
    buf_free(&g); buf_free(&g2); buf_free(&small);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool rejects_only = argc == 2 && !strcmp(argv[1], "--rejects-only");
    if (!rejects_only && argc != 3 && argc != 5) {
        printf("usage: %s A.ivf B.ivf [A10.ivf B10.ivf]   (two clips of one size and depth; optionally a 10-bit pair)\n"
               "       %s --rejects-only\n", argv[0], argv[0]);
        return SKIP;
    }
    Clip clip[4]; int nclip = rejects_only ? 0 : argc - 1;
    for (int i = 0; i < nclip; i++) if (load_clip(&clip[i], argv[1 + i])) return SKIP;
    for (int i = 0; i + 1 < nclip; i += 2)
        if (clip[i].w != clip[i + 1].w || clip[i].h != clip[i + 1].h || clip[i].ten != clip[i + 1].ten) {
            printf("%s and %s differ in size or bit depth: the re-create stage needs one frame format\n", clip[i].path, clip[i + 1].path);
            return SKIP;
        }
    if (heap_open()) { printf("no dma-heap to allocate from (%s): %s\n", getenv("IMPORT_HEAP") ? getenv("IMPORT_HEAP") : "/dev/dma_heap/system-uncached, system, /dev/udmabuf", strerror(errno)); return SKIP; }

    const char *nodes[] = { "/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/renderD130", "/dev/dri/card0", NULL };
    VADisplay dpy = NULL; int fd = -1, maj, min;
    for (int i = 0; nodes[i]; i++) {
        fd = open(nodes[i], O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        dpy = vaGetDisplayDRM(fd);
        if (dpy && vaInitialize(dpy, &maj, &min) == VA_STATUS_SUCCESS) { printf("VA %d.%d on %s: %s\n", maj, min, nodes[i], vaQueryVendorString(dpy)); break; }
        dpy = NULL; close(fd); fd = -1;
    }
    if (!dpy) { printf("no VA display\n"); return SKIP; }

    for (int i = 0; i + 1 < nclip; i += 2) {
        int before = failures;
        run_pair(dpy, &clip[i], &clip[i + 1]);
        if (clip[i].ref[0] && clip[i + 1].ref[0]) {                                           /* these need the references */
            run_pool(dpy, &clip[i], &clip[i + 1]);
            run_guards(dpy, &clip[i]);
            run_lifetime(dpy, &clip[i]);
        } else if (failures == before) FAIL("no reference pictures");
    }
    run_rejects(dpy);

    vaTerminate(dpy); close(fd);
    for (int i = 0; i < nclip; i++) for (int k = 0; k < MAX_PICS; k++) free(clip[i].data[k]);
    if (rejects_only) note_not_run("every stage that decodes (no clips given)");
    printf("%s: %d failure%s%s%s%s\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s",
           not_run[0] ? " (not run: " : "", not_run, not_run[0] ? ")" : "");
    return failures ? 1 : 0;
}
