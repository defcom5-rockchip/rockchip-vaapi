/* import-desc-test — the descriptor checks behind imported surfaces (src/import.c), on any machine.
 *
 * vaCreateSurfaces with a client dma-buf must either use exactly the layout the client describes or fail.  This runs
 * the two descriptor readers (DRM_PRIME_2 and DRM_PRIME) and the layout check over good and bad descriptions and
 * compares every answer.  No VA display, no hardware, no dma-buf: only the libva headers are needed.
 * tests/va-import-surfaces.c checks the same refusals, and the decode, through a real driver on the board.
 *
 * Build: cc -O2 -Wall -Isrc -o import-desc-test tests/import-desc-test.c src/import.c
 * Run:   ./import-desc-test          (prints one line per case; exit status 0 = PASS, 1 = FAIL)
 */
#include <stdio.h>
#include <string.h>

#include "import.h"

#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_NV12   FOURCC('N','V','1','2')
#define DRM_P010   FOURCC('P','0','1','0')
#define DRM_R8     FOURCC('R','8',' ',' ')
#define DRM_GR88   FOURCC('G','R','8','8')
#define DRM_R16    FOURCC('R','1','6',' ')
#define DRM_GR1616 FOURCC('G','R','3','2')

static int failures, cases;

/* a description as vaExportSurfaceHandle gives it for a w x h surface: pitch in bytes, chroma after `rows` rows */
static VADRMPRIMESurfaceDescriptor prime2(int ten, int composed, uint32_t pitch, uint32_t rows) {
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d);
    d.fourcc = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    d.num_objects = 1;
    d.objects[0].fd = 7; d.objects[0].size = pitch * rows + pitch * (rows / 2);
    if (composed) {
        d.num_layers = 1; d.layers[0].drm_format = ten ? DRM_P010 : DRM_NV12; d.layers[0].num_planes = 2;
        d.layers[0].pitch[0] = d.layers[0].pitch[1] = pitch; d.layers[0].offset[1] = pitch * rows;
    } else {
        d.num_layers = 2;
        d.layers[0].drm_format = ten ? DRM_R16 : DRM_R8;      d.layers[0].num_planes = 1; d.layers[0].pitch[0] = pitch;
        d.layers[1].drm_format = ten ? DRM_GR1616 : DRM_GR88; d.layers[1].num_planes = 1; d.layers[1].pitch[0] = pitch;
        d.layers[1].offset[0] = pitch * rows;
    }
    return d;
}

static uintptr_t two_fds[2] = { 7, 8 };
static uintptr_t wide_fd[1] = { (uintptr_t)0x100000005ULL };      /* not a file descriptor: must not be cut down to 5 */
static VASurfaceAttribExternalBuffers extbuf(int ten, uint32_t pitch, uint32_t rows) {
    VASurfaceAttribExternalBuffers e;
    memset(&e, 0, sizeof e);
    e.pixel_format = ten ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    e.num_planes = 2; e.pitches[0] = e.pitches[1] = pitch; e.offsets[1] = pitch * rows;
    e.data_size = pitch * rows + pitch * (rows / 2);
    e.buffers = two_fds; e.num_buffers = 2;
    return e;
}

/* expect: 0 = accepted with these strides, otherwise the VA error */
static void check(const char *name, VAStatus got, const char *why, VAStatus want, const RkImport *im, int hs, int vs,
                  int want_hs, int want_vs, uint32_t want_pitch, uint32_t want_uv) {
    cases++;
    int ok = got == want;
    if (ok && want == VA_STATUS_SUCCESS)
        ok = hs == want_hs && vs == want_vs && im->pitch == want_pitch && im->uv_offset == want_uv;
    if (ok && want != VA_STATUS_SUCCESS) ok = why[0] != 0;        /* a refusal must say why */
    if (!ok) failures++;
    if (got == VA_STATUS_SUCCESS)
        printf("%-4s %-52s accepted: pitch %u, chroma at %u, stride %dx%d\n", ok ? "ok" : "FAIL", name, im->pitch, im->uv_offset, hs, vs);
    else
        printf("%-4s %-52s refused 0x%x: %s\n", ok ? "ok" : "FAIL", name, (unsigned)got, why);
    if (!ok) printf("     expected %s 0x%x%s\n", want == VA_STATUS_SUCCESS ? "acceptance" : "refusal", (unsigned)want,
                    want == VA_STATUS_SUCCESS ? " with other values" : "");
}

static void p2(const char *name, VADRMPRIMESurfaceDescriptor d, unsigned w, unsigned h, VAStatus want, int whs, int wvs) {
    RkImport im; char why[RK_IMPORT_WHY] = ""; int hs = 0, vs = 0;
    memset(&im, 0, sizeof im);
    VAStatus st = rk_import_from_prime2(&d, &im, why);
    if (st == VA_STATUS_SUCCESS) st = rk_import_layout(&im, w, h, &hs, &vs, why);
    uint32_t wp = d.layers[0].pitch[0], wuv = d.num_layers == 1 ? d.layers[0].offset[1] : d.layers[1].offset[0];
    check(name, st, why, want, &im, hs, vs, whs, wvs, wp, wuv);
}

static void eb(const char *name, VASurfaceAttribExternalBuffers e, unsigned idx, unsigned w, unsigned h, VAStatus want, int whs, int wvs, int want_fd) {
    RkImport im; char why[RK_IMPORT_WHY] = ""; int hs = 0, vs = 0;
    memset(&im, 0, sizeof im);
    VAStatus st = rk_import_from_extbuf(&e, idx, &im, why);
    if (st == VA_STATUS_SUCCESS) st = rk_import_layout(&im, w, h, &hs, &vs, why);
    check(name, st, why, want, &im, hs, vs, whs, wvs, e.pitches[0], e.offsets[1]);
    if (st == VA_STATUS_SUCCESS && im.fd != want_fd) { failures++; printf("FAIL %s: fd %d taken, %d expected\n", name, im.fd, want_fd); }
}

int main(void) {
    const VAStatus OKAY = VA_STATUS_SUCCESS, INVAL = VA_STATUS_ERROR_INVALID_PARAMETER,
                   RTFMT = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT, MEMTYPE = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    VADRMPRIMESurfaceDescriptor d;
    VASurfaceAttribExternalBuffers e;

    /* what the driver itself exports, read back: 3840x2160 -> pitch 3840, 2160 rows; 1920x1080 -> 1920, 1088 */
    p2("NV12 3840x2160 composed (own export)",        prime2(0, 1, 3840, 2160), 3840, 2160, OKAY, 3840, 2160);
    p2("NV12 3840x2160 separate layers (own export)", prime2(0, 0, 3840, 2160), 3840, 2160, OKAY, 3840, 2160);
    p2("P010 3840x2160 separate layers (own export)", prime2(1, 0, 7680, 2160), 3840, 2160, OKAY, 3840, 2160);
    p2("P010 3840x2160 composed",                     prime2(1, 1, 7680, 2160), 3840, 2160, OKAY, 3840, 2160);
    p2("NV12 1920x1080, 1088 rows",                   prime2(0, 1, 1920, 1088), 1920, 1080, OKAY, 1920, 1088);
    /* a layout of the client's own: wider pitch, more rows, a pitch that is no multiple of 64 */
    p2("NV12 1280x720, pitch 1344, 736 rows",         prime2(0, 1, 1344, 736), 1280, 720, OKAY, 1344, 736);
    p2("NV12 854x480, pitch 854 (no alignment)",      prime2(0, 0, 854, 480), 854, 480, OKAY, 854, 480);
    p2("P010 1280x720, pitch 2688",                   prime2(1, 0, 2688, 736), 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 1, 1344, 736); d.objects[0].drm_format_modifier = 0x00ffffffffffffffULL;
    p2("modifier DRM_FORMAT_MOD_INVALID (none stated)", d, 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 1, 1344, 736); d.objects[0].size = 0;
    p2("size not stated",                             d, 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 1, 1344, 736); d.objects[0].size = 1344 * 736 + 1344 * 360;      /* chroma plane only as tall as the picture needs */
    p2("chroma plane of 360 rows for 720",            d, 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 0, 1344, 736); d.num_objects = 2; d.objects[1] = d.objects[0];   /* a spare object nobody refers to */
    p2("two objects, both planes in the first",       d, 1280, 720, OKAY, 1344, 736);

    d = prime2(0, 1, 1344, 736); d.fourcc = VA_FOURCC('Y','V','1','2');
    p2("fourcc YV12",                                 d, 1280, 720, RTFMT, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].drm_format = FOURCC('X','R','2','4');
    p2("NV12 with an XR24 layer",                     d, 1280, 720, RTFMT, 0, 0);
    d = prime2(0, 0, 1344, 736); d.layers[1].drm_format = DRM_GR1616;
    p2("NV12 with a 16-bit chroma layer",             d, 1280, 720, RTFMT, 0, 0);
    d = prime2(1, 1, 2688, 736); d.layers[0].drm_format = DRM_NV12;
    p2("P010 with an NV12 layer",                     d, 1280, 720, RTFMT, 0, 0);
    d = prime2(0, 1, 1344, 736); d.objects[0].drm_format_modifier = 0x0800000000000001ULL;
    p2("non-linear modifier",                         d, 1280, 720, MEMTYPE, 0, 0);
    d = prime2(0, 0, 1344, 736); d.num_objects = 2; d.objects[1] = d.objects[0]; d.layers[1].object_index[0] = 1;
    p2("planes in two objects",                       d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 0, 1344, 736); d.layers[0].object_index[0] = d.layers[1].object_index[0] = 3;
    p2("object index beyond num_objects",             d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.num_objects = 0;
    p2("no objects",                                  d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.num_objects = 5;
    p2("five objects",                                d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.num_layers = 0;
    p2("no layers",                                   d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.num_layers = 3; d.layers[0].num_planes = 1; d.layers[1] = d.layers[0]; d.layers[2] = d.layers[0];
    p2("three layers",                                d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].num_planes = 3;
    p2("three planes in one layer",                   d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].num_planes = 1;
    p2("one plane only",                              d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 0, 1344, 736); d.layers[1].num_planes = 2;
    p2("three planes over two layers",                d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].offset[0] = 64;
    p2("luma not at offset 0",                        d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].pitch[1] = 672;
    p2("two different pitches",                       d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1216, 736);
    p2("pitch narrower than the picture",             d, 1280, 720, INVAL, 0, 0);
    d = prime2(1, 1, 1344, 736);
    p2("P010 pitch that holds only half the samples", d, 1280, 720, INVAL, 0, 0);
    d = prime2(1, 0, 2689, 736);
    p2("P010 with an odd pitch",                      d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 0, 736);
    p2("pitch 0",                                     d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].offset[1] += 100;
    p2("chroma offset that is not whole rows",        d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 704);
    p2("chroma starting inside the luma rows",        d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.layers[0].offset[1] = 0;
    p2("chroma at offset 0",                          d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.objects[0].size = 1344 * 736 + 1344 * 359;
    p2("stated size one chroma row short",            d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.width = 1280; d.height = 720;
    p2("descriptor states the picture size",          d, 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 1, 1344, 736); d.width = 1344; d.height = 736;
    p2("descriptor states a larger size (the coded one)", d, 1280, 720, OKAY, 1344, 736);
    d = prime2(0, 1, 1344, 736); d.width = 640; d.height = 720;
    p2("descriptor states a narrower buffer than asked for", d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.width = 1280; d.height = 360;
    p2("descriptor states a lower buffer than asked for", d, 1280, 720, INVAL, 0, 0);
    d = prime2(0, 1, 1344, 736); d.objects[0].fd = -1;
    p2("fd -1",                                       d, 1280, 720, INVAL, 0, 0);
    p2("width 0",                                     prime2(0, 1, 1344, 736), 0, 720, INVAL, 0, 0);
    p2("8192 wide (beyond the advertised 7680)",      prime2(0, 1, 8192, 4320), 8192, 4320, INVAL, 0, 0);
    p2("4336 high (beyond the advertised 4320)",      prime2(0, 1, 7680, 4336), 7680, 4336, INVAL, 0, 0);
    p2("NV12 7680x4320, the largest advertised",      prime2(0, 1, 7680, 4320), 7680, 4320, OKAY, 7680, 4320);
    p2("P010 7680x4320, the largest advertised",      prime2(1, 0, 15360, 4320), 7680, 4320, OKAY, 7680, 4320);
    d = prime2(0, 1, 65536, 4320); d.layers[0].offset[1] = 0xffff0000u; d.objects[0].size = 0;
    p2("a layout too large for the driver's arithmetic", d, 3840, 2160, INVAL, 0, 0);

    /* exactly what Chromium 156 sent on the board for a pooled 4K frame: one fd, the dma-buf's real size (the driver
       allocates 3 bytes a sample), picture size filled in, no flags */
    e = extbuf(0, 3840, 2160); e.num_buffers = 1; e.data_size = 24883200; e.width = 3840; e.height = 2160;
    eb("DRM_PRIME as Chromium sends it (4K pooled frame)", e, 0, 3840, 2160, OKAY, 3840, 2160, 7);
    eb("DRM_PRIME NV12 3840x2160, first buffer",      extbuf(0, 3840, 2160), 0, 3840, 2160, OKAY, 3840, 2160, 7);
    eb("DRM_PRIME NV12 3840x2160, second buffer",     extbuf(0, 3840, 2160), 1, 3840, 2160, OKAY, 3840, 2160, 8);
    eb("DRM_PRIME P010 3840x2160",                    extbuf(1, 7680, 2160), 0, 3840, 2160, OKAY, 3840, 2160, 7);
    e = extbuf(0, 1344, 736); e.data_size = 0;
    eb("DRM_PRIME size not stated",                   e, 0, 1280, 720, OKAY, 1344, 736, 7);
    eb("DRM_PRIME third surface, two buffers",        extbuf(0, 1344, 736), 2, 1280, 720, INVAL, 0, 0, 0);
    if (sizeof(uintptr_t) > sizeof(int)) {
        e = extbuf(0, 1344, 736); e.buffers = wide_fd; e.num_buffers = 1;
        eb("DRM_PRIME buffer value beyond an int",        e, 0, 1280, 720, INVAL, 0, 0, 0);
    }
    e = extbuf(0, 1344, 736); e.buffers = NULL;
    eb("DRM_PRIME no buffer list",                    e, 0, 1280, 720, INVAL, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.num_planes = 3;
    eb("DRM_PRIME three planes",                      e, 0, 1280, 720, INVAL, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.pitches[1] = 2688;
    eb("DRM_PRIME two different pitches",             e, 0, 1280, 720, INVAL, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.offsets[0] = 4096;
    eb("DRM_PRIME luma not at offset 0",              e, 0, 1280, 720, INVAL, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.pixel_format = VA_FOURCC('I','4','2','0');
    eb("DRM_PRIME pixel format I420",                 e, 0, 1280, 720, RTFMT, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.flags = VA_SURFACE_EXTBUF_DESC_PROTECTED;
    eb("DRM_PRIME protected buffer",                  e, 0, 1280, 720, MEMTYPE, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.flags = VA_SURFACE_EXTBUF_DESC_ENABLE_TILING;
    eb("DRM_PRIME tiled buffer",                      e, 0, 1280, 720, MEMTYPE, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.width = 1280; e.height = 368;
    eb("DRM_PRIME descriptor states a lower buffer",   e, 0, 1280, 720, INVAL, 0, 0, 0);
    e = extbuf(0, 1344, 736); e.data_size = 1344 * 736;
    eb("DRM_PRIME stated size without the chroma",    e, 0, 1280, 720, INVAL, 0, 0, 0);

    /* the size a picture needs: all rows up to the chroma plane, one chroma row per two picture rows */
    RkImport im = { .fd = 7, .ten = false, .pitch = 1344, .uv_offset = 1344 * 736, .size = 0 };
    cases += 2;
    if (rk_import_need(&im, 720) != 1344ull * 736 + 1344ull * 360) { failures++; printf("FAIL need(720)\n"); } else printf("ok   bytes needed for 720 rows\n");
    if (rk_import_need(&im, 721) != 1344ull * 736 + 1344ull * 361) { failures++; printf("FAIL need(721)\n"); } else printf("ok   bytes needed for 721 rows (odd height)\n");
    char why[RK_IMPORT_WHY] = "";
    cases += 2;
    if (rk_import_from_prime2(NULL, &im, why) != INVAL) { failures++; printf("FAIL NULL DRM_PRIME_2 descriptor accepted\n"); } else printf("ok   NULL DRM_PRIME_2 descriptor refused\n");
    if (rk_import_from_extbuf(NULL, 0, &im, why) != INVAL) { failures++; printf("FAIL NULL DRM_PRIME descriptor accepted\n"); } else printf("ok   NULL DRM_PRIME descriptor refused\n");

    printf("%s: %d of %d cases as expected\n", failures ? "FAIL" : "PASS", cases - failures, cases);
    return failures ? 1 : 0;
}
