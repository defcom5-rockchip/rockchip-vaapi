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
 *               (an old driver leaves the first clip in the re-imported ones: "the stale-picture bug")
 *   rejects     descriptions the driver cannot honour must fail, one by one
 *
 * Build (on the board):
 *   cc -O2 -Wall -o va-import-surfaces tests/va-import-surfaces.c -lva -lva-drm
 * Clips: two short clips of one size and bit depth without hidden frames, e.g.
 *   ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 8 -c:v libvpx-vp9 -pix_fmt yuv420p \
 *          -auto-alt-ref 0 -lag-in-frames 0 a-vp9.ivf
 *   ffmpeg -f lavfi -i smptebars=size=1280x720:rate=30 -frames:v 8 -c:v libvpx -pix_fmt yuv420p \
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
#define SKIP       77

static int failures;
#define FAIL(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); failures++; } while (0)
#define OK(...)   do { printf("  ok:   " __VA_ARGS__); printf("\n"); } while (0)

/* ── clips (IVF) ─────────────────────────────────────────────────────────── */
typedef struct {
    const char *path;
    uint32_t    fourcc;                  /* 'VP90' or 'VP80' */
    int         w, h, n;
    bool        ten;                     /* VP9 profile 2 */
    uint8_t    *data[MAX_PICS];
    uint32_t    size[MAX_PICS];
    uint64_t    ref[MAX_PICS];           /* picture hashes from ordinary surfaces */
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
    d->objects[0].fd = b->fd; d->objects[0].size = (uint32_t)b->size; d->objects[0].drm_format_modifier = 0;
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
    e->data_size = (uint32_t)b[0].size;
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

/* Decode the clip's pictures, picture i into surface i, in a context of its own. */
static int decode_clip(VADisplay dpy, const Clip *c, VASurfaceID *sid) {
    VAProfile prof = c->fourcc == FOURCC('V','P','8','0') ? VAProfileVP8Version0_3 : c->ten ? VAProfileVP9Profile2 : VAProfileVP9Profile0;
    VAConfigID cfg; VAContextID ctx;
    VAStatus st = vaCreateConfig(dpy, prof, VAEntrypointVLD, NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateConfig(%s): %s\n", c->path, vaErrorStr(st)); return -1; }
    st = vaCreateContext(dpy, cfg, c->w, c->h, VA_PROGRESSIVE, sid, c->n, &ctx);
    if (st != VA_STATUS_SUCCESS) { printf("  vaCreateContext(%s): %s\n", c->path, vaErrorStr(st)); vaDestroyConfig(dpy, cfg); return -1; }
    int rc = 0;
    for (int i = 0; i < c->n && rc == 0; i++) {
        VABufferID buf = VA_INVALID_ID;
        if ((st = vaBeginPicture(dpy, ctx, sid[i])) != VA_STATUS_SUCCESS ||
            (st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType, c->size[i], 1, c->data[i], &buf)) != VA_STATUS_SUCCESS ||
            (st = vaRenderPicture(dpy, ctx, &buf, 1)) != VA_STATUS_SUCCESS ||
            (st = vaEndPicture(dpy, ctx)) != VA_STATUS_SUCCESS) {
            printf("  decode of %s frame %d: %s\n", c->path, i, vaErrorStr(st)); rc = -1;
        }
        if (buf != VA_INVALID_ID) vaDestroyBuffer(dpy, buf);
        if (rc == 0 && (st = vaSyncSurface(dpy, sid[i])) != VA_STATUS_SUCCESS) {
            printf("  vaSyncSurface(%s frame %d): %s\n", c->path, i, vaErrorStr(st)); rc = -1;
        }
    }
    vaDestroyContext(dpy, ctx);
    vaDestroyConfig(dpy, cfg);
    return rc;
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
    if (decode_clip(dpy, b, sid)) FAIL("decode of the second clip into the re-imported surfaces failed");
    else {
        int good = 0, stale = 0;
        for (int i = 0; i < n; i++) {
            uint64_t x = buf_hash(&buf[i], w, h, ten);
            good += x == b->ref[i]; stale += x == a->ref[i];
        }
        if (good == n) OK("all %d client buffers now hold the second clip", n);
        else FAIL("%d of %d client buffers hold the second clip; %d still hold the FIRST clip's picture (the stale-picture bug)", good, n, stale);
    }
    vaDestroySurfaces(dpy, sid, n);
    OK("surfaces destroyed; the client's mappings are still its own");
out:
    for (int i = 0; i < made; i++) buf_free(&buf[i]);
}

/* A driver-allocated surface the way Chromium makes one for its frame pool: one surface per call, the usage hint as
   the only attribute, then vaSyncSurface and vaExportSurfaceHandle before anything is decoded into it.  The export
   is mapped read-only: it is what Chromium's compositor would sample. */
static int pool_frame(VADisplay dpy, int w, int h, bool ten, VASurfaceID *sid, Buf *p) {
    VASurfaceAttrib hint = { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                             .value = { .type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER } };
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
    p->pitch = d.layers[0].pitch[0];
    p->rows = p->pitch ? d.layers[1].offset[0] / p->pitch : 0;
    if (fstat(p->fd, &sb) == 0) p->ino = sb.st_ino;
    p->map = mmap(NULL, p->size, PROT_READ, MAP_SHARED, p->fd, 0);
    if (p->map == MAP_FAILED) p->map = NULL;
    if (d.num_objects != 1 || d.num_layers != 2 || !p->map || p->rows < (uint32_t)h) { buf_free(p); vaDestroySurfaces(dpy, sid, 1); return -1; }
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
    int got = 0, good = 0;
    memset(&extra, 0, sizeof extra); extra.fd = -1;
    for (; got < n; got++) if (pool_frame(dpy, w, h, ten, &sid[got], &pool[got])) break;
    if (got < n) { FAIL("could not allocate, export and map surface %d of %d", got + 1, n); if (got) vaDestroySurfaces(dpy, sid, got); goto out; }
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
    }
    if (ns == n - 1) {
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
    for (int i = 0; i < got; i++) buf_free(&pool[i]);
    buf_free(&extra);
}

static void expect_refusal(const char *what, VAStatus st, VADisplay dpy, VASurfaceID *sid, unsigned n) {
    if (st == VA_STATUS_SUCCESS) { FAIL("%s: accepted", what); vaDestroySurfaces(dpy, sid, (int)n); }
    else OK("%s: refused (%s)", what, vaErrorStr(st));
}

static void run_rejects(VADisplay dpy) {
    const int w = 640, h = 368;
    const uint32_t pitch = 704, rows = 384;
    printf("== rejects: descriptions the driver cannot honour (%dx%d NV12, heap %s)\n", w, h, heap_name);
    Buf g, g2, small;
    if (buf_make(&g, pitch, rows) || buf_make(&g2, pitch, rows) || buf_make(&small, 64, 32)) { FAIL("could not allocate the test buffers"); return; }
    VADRMPRIMESurfaceDescriptor d; VASurfaceAttribExternalBuffers e; uintptr_t fds[2];
    VASurfaceID sid[2]; VASurfaceAttrib a[2]; VAStatus st;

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

    fill_prime2(&d, &g, w, h, false, true); d.fourcc = VA_FOURCC('Y','V','1','2');
    expect_refusal("fourcc YV12", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].drm_format = FOURCC('X','R','2','4');
    expect_refusal("NV12 with an XR24 layer", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].drm_format_modifier = 0x0800000000000001ULL;
    expect_refusal("a non-linear format modifier", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, false); d.num_objects = 2; d.objects[1] = d.objects[0]; d.objects[1].fd = g2.fd; d.layers[1].object_index[0] = 1;
    expect_refusal("planes in two objects", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.num_layers = 3; d.layers[0].num_planes = 1; d.layers[1] = d.layers[0]; d.layers[2] = d.layers[0];
    expect_refusal("three layers", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].pitch[0] = d.layers[0].pitch[1] = (uint32_t)w - 64;
    expect_refusal("a pitch narrower than the picture", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].pitch[1] = pitch / 2;
    expect_refusal("two different pitches", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[1] += 100;
    expect_refusal("a chroma offset that is not whole rows", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[1] = pitch * (uint32_t)(h - 16);
    expect_refusal("chroma starting inside the luma rows", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.layers[0].offset[0] = 64;
    expect_refusal("luma not at offset 0", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].size = pitch * rows;
    expect_refusal("a stated size too small for the picture", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = small.fd; d.objects[0].size = 0;
    expect_refusal("a buffer too small for the picture (size not stated)", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = small.fd;
    expect_refusal("a buffer smaller than its description says", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true);
    expect_refusal("two surfaces from one DRM_PRIME_2 descriptor", import_prime2(dpy, &d, w, h, false, sid, 2), dpy, sid, 2);
    fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = -1;
    expect_refusal("fd -1", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);

    int notbuf = memfd_create("va-import-not-a-dmabuf", MFD_CLOEXEC);
    if (notbuf >= 0 && ftruncate(notbuf, (off_t)g.size) == 0) {
        fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = notbuf;
        expect_refusal("a fd that is not a dma-buf (memfd)", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
    } else printf("  note: no memfd, the not-a-dma-buf case was not run\n");
    if (notbuf >= 0) close(notbuf);

    int ro = heap_alloc(g.size, O_RDONLY | O_CLOEXEC);
    if (ro >= 0) {
        fill_prime2(&d, &g, w, h, false, true); d.objects[0].fd = ro;
        expect_refusal("a read-only dma-buf", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);
        close(ro);
    } else printf("  note: the heap gave no read-only fd (%s), that case was not run\n", strerror(errno));

    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, NULL);
    expect_refusal("DRM_PRIME_2 without a descriptor", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 1), dpy, sid, 1);
    fill_prime2(&d, &g, w, h, false, true);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR, &d);
    expect_refusal("memory type USER_PTR", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), dpy, sid, 1);

    fill_prime2(&d, &g, w, h, false, true);                   /* an NV12 buffer for a call that asks for 10 bits */
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d);
    expect_refusal("RT format YUV420_10 with an NV12 buffer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420_10, w, h, sid, 1, a, 2), dpy, sid, 1);
    {
        VASurfaceAttrib a3[3];
        attr_mem(a3, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d);
        a3[2].type = VASurfaceAttribPixelFormat; a3[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
        a3[2].value.type = VAGenericValueTypeInteger; a3[2].value.value.i = (int)VA_FOURCC_P010;
        expect_refusal("a P010 pixel format attribute with an NV12 buffer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a3, 3), dpy, sid, 1);
    }
    fill_prime2(&d, &g, w, h, false, true); d.width = (uint32_t)w / 2;
    expect_refusal("a descriptor that states a narrower buffer than the surface", import_prime2(dpy, &d, w, h, false, sid, 1), dpy, sid, 1);

    fill_prime2(&d, &g, w, h, false, true);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d); a[0].value.type = VAGenericValueTypePointer; a[0].value.value.p = &d;
    expect_refusal("a memory type attribute that is not an integer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), dpy, sid, 1);
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &d); a[1].value.type = VAGenericValueTypeInteger; a[1].value.value.i = g.fd;
    expect_refusal("a descriptor attribute that is not a pointer", vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 2), dpy, sid, 1);

    /* not an import: the whole mask the driver lists, and no buffer.  The driver allocates, as it always did. */
    attr_mem(a, VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, NULL);
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, sid, 1, a, 1);
    if (st != VA_STATUS_SUCCESS) FAIL("memory type VA|DRM_PRIME_2 without a buffer was refused (%s): it must allocate", vaErrorStr(st));
    else { OK("memory type VA|DRM_PRIME_2 without a buffer: allocated by the driver"); vaDestroySurfaces(dpy, sid, 1); }

    fill_extbuf(&e, fds, &g, 1, w, h, false);
    expect_refusal("DRM_PRIME: two surfaces, one buffer", import_extbuf(dpy, &e, w, h, false, sid, 2), dpy, sid, 2);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.pitches[1] = pitch * 2;
    expect_refusal("DRM_PRIME: two different pitches", import_extbuf(dpy, &e, w, h, false, sid, 1), dpy, sid, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.num_planes = 3;
    expect_refusal("DRM_PRIME: three planes", import_extbuf(dpy, &e, w, h, false, sid, 1), dpy, sid, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.pixel_format = VA_FOURCC('I','4','2','0');
    expect_refusal("DRM_PRIME: pixel format I420", import_extbuf(dpy, &e, w, h, false, sid, 1), dpy, sid, 1);
    fill_extbuf(&e, fds, &g, 1, w, h, false); e.flags = VA_SURFACE_EXTBUF_DESC_PROTECTED;
    expect_refusal("DRM_PRIME: protected buffer", import_extbuf(dpy, &e, w, h, false, sid, 1), dpy, sid, 1);
    Buf pair[2] = { g, small };                           /* the second buffer is bad: the first surface must be undone */
    fill_extbuf(&e, fds, pair, 2, w, h, false); e.data_size = 0;
    expect_refusal("DRM_PRIME: second of two buffers too small", import_extbuf(dpy, &e, w, h, false, sid, 2), dpy, sid, 2);

    /* refusals must leave nothing behind: the full surface table (128) can still be filled and emptied, twice */
    fill_prime2(&d, &g, w, h, false, true);
    for (int round = 0; round < 2; round++) {
        VASurfaceID many[128]; int k = 0;
        for (; k < 128; k++) if (import_prime2(dpy, &d, w, h, false, &many[k], 1) != VA_STATUS_SUCCESS) break;
        if (k) vaDestroySurfaces(dpy, many, k);
        if (k < 128) { FAIL("only %d of 128 imports of one buffer fitted in round %d: the refusals or the destroys left surfaces behind", k, round + 1); break; }
        if (round == 1) OK("128 surfaces imported and destroyed twice after the refusals: nothing left behind");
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
        if (clip[i].ref[0] && clip[i + 1].ref[0]) run_pool(dpy, &clip[i], &clip[i + 1]);      /* needs the references */
        else if (failures == before) FAIL("no reference pictures");
    }
    run_rejects(dpy);

    vaTerminate(dpy); close(fd);
    for (int i = 0; i < nclip; i++) for (int k = 0; k < MAX_PICS; k++) free(clip[i].data[k]);
    printf("%s: %d failure%s\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
