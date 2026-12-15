/* vpp-blit-test — the pixel work behind the video-processing entrypoint (src/vpp.c), on any machine.
 *
 * A VAEntrypointVideoProc blit scales a rectangle of one NV12/P010 picture into a rectangle of another.  This runs
 * rk_vpp_blit and rk_vpp_fill_outside against a second, deliberately plain implementation of the rule in src/vpp.h
 * (one sample at a time, no row reuse, no straight copies, numeric depth conversion) and compares the WHOLE
 * allocations, guard bytes and padding included: a sample in the wrong place, a row written twice, or a byte written
 * outside the rectangle or past the buffer all show.  It covers the blit Chromium 160+ makes for every new decode
 * surface (a 16x16 NV12 picture of zeros stretched over the surface, NV12 and P010), copies, up- and downscaling,
 * odd sizes and origins, all four depth pairs, buffers shorter than their picture, and a few thousand random cases.
 * It also watches that no blit reads its destination back (below).
 * No VA display, no hardware.  tests/va-vpp.c checks the same blit through a real driver on the board.
 *
 * Build: cc -O2 -Wall -o vpp-blit-test tests/vpp-blit-test.c         (src/vpp.c is compiled into it, see below)
 * Run:   ./vpp-blit-test [-v]        (-v: one line per case; exit status 0 = PASS, 1 = FAIL)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* src/vpp.c is compiled into this file with every memcpy it makes going through spy_memcpy, because a blit must never
   READ its destination.  On the board a destination is write-combined memory (MPP's uncached heap, the GPU's
   buffers), where reading a row back to write the next one costs many times the write.  In this test's ordinary
   memory such a blit is as fast as a good one and gives the same bytes, so only this watch sees it.  It sees the bulk
   moves, which is where a row gets reused; the sample-by-sample loop reads from memory the pixel code allocated
   itself.  Nothing below may use the names src/vpp.c keeps to itself: the plain implementation stays separate. */
static const uint8_t *watch_lo, *watch_hi;        /* the destination of the blit under test, while it runs */
static size_t watch_reads;
static void *spy_memcpy(void *to, const void *from, size_t n) {
    uintptr_t a = (uintptr_t)from;
    if (n && watch_lo && a < (uintptr_t)watch_hi && a + n > (uintptr_t)watch_lo) watch_reads++;
    return memcpy(to, from, n);
}
#define memcpy spy_memcpy
#include "../src/vpp.c"
#undef memcpy

#define GUARD 64
#define SENT  0xa5

static int failures, cases, verbose;

typedef struct { RkVppImage im; uint8_t *mem; size_t total; } Img;

static uint32_t rnd_state = 0x12345678u;
static uint32_t rnd(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return rnd_state >> 8; }
static int rnd_in(int lo, int hi) { return lo + (int)(rnd() % (uint32_t)(hi - lo + 1)); }

/* A picture w x h in a buffer of its own: `pitch` bytes per row, chroma after `vs` rows, room for `rows` luma rows
   (the rest up to vs is padding) and `uv_rows` chroma rows, guard bytes on both sides.  Everything is SENT. */
static Img mk(int w, int h, bool ten, size_t pitch, int vs, int rows, int uv_rows) {
    Img g;
    memset(&g, 0, sizeof g);
    g.total = GUARD + pitch * (size_t)vs + pitch * (size_t)uv_rows + GUARD;
    g.mem = malloc(g.total);
    if (!g.mem) { printf("out of memory\n"); exit(2); }
    memset(g.mem, SENT, g.total);
    g.im.base = g.mem + GUARD; g.im.pitch = pitch; g.im.uv_offset = pitch * (size_t)vs; g.im.ten = ten;
    g.im.width = w; g.im.height = h; g.im.rows = rows; g.im.uv_rows = uv_rows;
    return g;
}
/* the layout the driver gives its own surfaces: pitch 64-aligned, 16-aligned rows, room for everything */
static Img mk_own(int w, int h, bool ten) {
    int hs = (w + 63) & ~63, vs = (h + 15) & ~15;
    return mk(w, h, ten, (size_t)hs * (ten ? 2 : 1), vs, vs, vs / 2);
}
static Img dup_img(const Img *a) {
    Img g = *a;
    g.mem = malloc(a->total);
    if (!g.mem) { printf("out of memory\n"); exit(2); }
    memcpy(g.mem, a->mem, a->total);
    g.im.base = g.mem + GUARD;
    return g;
}
static void noise(Img *g) { for (size_t i = GUARD; i < g->total - GUARD; i++) g->mem[i] = (uint8_t)rnd(); }

/* ── the plain implementation ──────────────────────────────────── */
static int min_i(int a, int b) { return a < b ? a : b; }
/* units per row / rows a plane can be touched in: what the buffer holds, and no more than the picture */
static int cap_cols(const RkVppImage *m, int chroma) {
    int bps = m->ten ? 2 : 1;
    return chroma ? min_i((int)(m->pitch / (size_t)(2 * bps)), (m->width + 1) / 2) : min_i((int)(m->pitch / (size_t)bps), m->width);
}
static int cap_rows(const RkVppImage *m, int chroma) {
    return chroma ? min_i(m->uv_rows, (m->height + 1) / 2) : min_i(m->rows, m->height);
}
static uint8_t *at(const RkVppImage *m, int chroma, int comp, int x, int y) {
    size_t bps = m->ten ? 2 : 1;
    return m->base + (chroma ? m->uv_offset : 0) + (size_t)y * m->pitch + ((size_t)x * (chroma ? 2 : 1) + (size_t)comp) * bps;
}
static unsigned get(const RkVppImage *m, int chroma, int comp, int x, int y) {
    const uint8_t *p = at(m, chroma, comp, x, y);
    return m->ten ? (unsigned)p[0] | ((unsigned)p[1] << 8) : p[0];
}
static void put(const RkVppImage *m, int chroma, int comp, int x, int y, unsigned v) {
    uint8_t *p = at(m, chroma, comp, x, y);
    if (m->ten) { p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)(v >> 8); } else p[0] = (uint8_t)v;
}
/* For every destination unit i of n, the source unit k of m under its centre: 2nk <= (2i+1)m < 2n(k+1).  Found by
   counting upwards (k never decreases with i), not by the division the driver uses. */
static int *under_centres(int n, int m) {
    int *t = malloc((size_t)n * sizeof *t);
    if (!t) { printf("out of memory\n"); exit(2); }
    int k = 0;
    for (int i = 0; i < n; i++) {
        long long c = (2LL * i + 1) * m;
        while (2LL * n * (k + 1) <= c) k++;
        t[i] = k;
    }
    return t;
}
static void ref_plane(const RkVppImage *s, int so_x, int sn_x, int so_y, int sn_y,
                      const RkVppImage *d, int do_x, int dn_x, int do_y, int dn_y, int chroma) {
    int scols = cap_cols(s, chroma), srows = cap_rows(s, chroma), dcols = cap_cols(d, chroma), drows = cap_rows(d, chroma);
    if (scols <= 0 || srows <= 0) return;
    int *xm = under_centres(dn_x, sn_x), *ym = under_centres(dn_y, sn_y);
    for (int j = 0; j < dn_y; j++) {
        int y = do_y + j;
        if (y >= drows) continue;
        int sy = min_i(so_y + ym[j], srows - 1);
        for (int i = 0; i < dn_x; i++) {
            int x = do_x + i;
            if (x >= dcols) continue;
            int sx = min_i(so_x + xm[i], scols - 1);
            for (int c = 0; c < (chroma ? 2 : 1); c++) {
                unsigned v = get(s, chroma, c, sx, sy);
                if (s->ten && !d->ten) v >>= 8;
                else if (!s->ten && d->ten) v <<= 8;
                put(d, chroma, c, x, y, v);
            }
        }
    }
    free(xm); free(ym);
}
static void ref_blit(const RkVppImage *s, RkVppRect sr, const RkVppImage *d, RkVppRect dr) {
    ref_plane(s, sr.x, sr.w, sr.y, sr.h, d, dr.x, dr.w, dr.y, dr.h, 0);
    ref_plane(s, sr.x / 2, (sr.x + sr.w + 1) / 2 - sr.x / 2, sr.y / 2, (sr.y + sr.h + 1) / 2 - sr.y / 2,
              d, dr.x / 2, (dr.x + dr.w + 1) / 2 - dr.x / 2, dr.y / 2, (dr.y + dr.h + 1) / 2 - dr.y / 2, 1);
}
static void ref_fill_outside(const RkVppImage *d, RkVppRect dr, unsigned y, unsigned cb, unsigned cr) {
    unsigned sh = d->ten ? 8 : 0;
    for (int r = 0; r < cap_rows(d, 0); r++)
        for (int x = 0; x < cap_cols(d, 0); x++)
            if (x < dr.x || x >= dr.x + dr.w || r < dr.y || r >= dr.y + dr.h) put(d, 0, 0, x, r, y << sh);
    int cx0 = dr.x / 2, cx1 = (dr.x + dr.w + 1) / 2, cy0 = dr.y / 2, cy1 = (dr.y + dr.h + 1) / 2;
    for (int r = 0; r < cap_rows(d, 1); r++)
        for (int x = 0; x < cap_cols(d, 1); x++)
            if (x < cx0 || x >= cx1 || r < cy0 || r >= cy1) { put(d, 1, 0, x, r, cb << sh); put(d, 1, 1, x, r, cr << sh); }
}

/* ── the checks ────────────────────────────────────────────────── */
static void verdict(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void verdict(bool ok, const char *fmt, ...) {
    cases++;
    if (ok && !verbose) return;
    va_list ap; va_start(ap, fmt);
    printf("%s ", ok ? "ok:  " : "FAIL:"); vprintf(fmt, ap); printf("\n");
    va_end(ap);
    if (!ok) failures++;
}
static size_t first_diff(const Img *a, const Img *b) {
    for (size_t i = 0; i < a->total; i++) if (a->mem[i] != b->mem[i]) return i;
    return (size_t)-1;
}

/* one blit, optionally after a fill of the outside, against the plain implementation */
static bool one(Img *s, RkVppRect sr, Img *d, RkVppRect dr, bool fill, const char *what) {
    Img want = dup_img(d);
    Img src0 = dup_img(s);
    if (fill) ref_fill_outside(&want.im, dr, 0x51, 0x5a, 0xf0);
    ref_blit(&s->im, sr, &want.im, dr);
    watch_lo = d->mem; watch_hi = d->mem + d->total; watch_reads = 0;
    if (fill) rk_vpp_fill_outside(&d->im, dr, 0x51, 0x5a, 0xf0);
    bool ret = rk_vpp_blit(&s->im, sr, &d->im, dr);
    size_t reads = watch_reads;
    watch_lo = watch_hi = NULL;
    size_t at_d = first_diff(d, &want), at_s = first_diff(s, &src0);
    bool ok = ret && at_d == (size_t)-1 && at_s == (size_t)-1 && reads == 0;
    verdict(ok, "%s: %dx%d %s [%d,%d %dx%d] -> %dx%d %s [%d,%d %dx%d]%s%s%s%s%s", what,
            s->im.width, s->im.height, s->im.ten ? "P010" : "NV12", sr.x, sr.y, sr.w, sr.h,
            d->im.width, d->im.height, d->im.ten ? "P010" : "NV12", dr.x, dr.y, dr.w, dr.h, fill ? " + fill" : "",
            ret ? "" : " (returned false)", at_d == (size_t)-1 ? "" : " (destination differs)", at_s == (size_t)-1 ? "" : " (SOURCE WRITTEN)",
            reads ? " (DESTINATION READ BACK)" : "");
    if (!ok && at_d != (size_t)-1) {
        long off = (long)at_d - GUARD;
        printf("       first difference at buffer byte %ld (row %ld, byte %ld of %s): got 0x%02x, want 0x%02x\n", off,
               off < 0 ? -1L : (long)((size_t)off >= d->im.uv_offset ? ((size_t)off - d->im.uv_offset) / d->im.pitch : (size_t)off / d->im.pitch),
               off < 0 ? -1L : (long)((size_t)off >= d->im.uv_offset ? ((size_t)off - d->im.uv_offset) % d->im.pitch : (size_t)off % d->im.pitch),
               off < 0 ? "the guard" : (size_t)off >= d->im.uv_offset ? "chroma" : "luma", d->mem[at_d], want.mem[at_d]);
    }
    free(want.mem); free(src0.mem);
    return ok;
}
static RkVppRect whole(const Img *g) { RkVppRect r = { 0, 0, g->im.width, g->im.height }; return r; }

/* the blit Chromium 160+ makes for every newly allocated decode surface: 16x16 NV12, all zero, over the surface */
static void chromium_clear(int w, int h, bool ten) {
    Img s = mk_own(16, 16, false), d = mk_own(w, h, ten);
    memset(s.im.base, 0, s.total - 2 * GUARD);            /* a zero-initialised I420 frame uploaded as NV12 */
    /* the destination holds an old picture (an imported, pooled buffer): everything but the padding must go */
    for (int r = 0; r < h; r++) memset(d.im.base + (size_t)r * d.im.pitch, 0x33, (size_t)w * (ten ? 2 : 1));
    for (int r = 0; r < (h + 1) / 2; r++) memset(d.im.base + d.im.uv_offset + (size_t)r * d.im.pitch, 0x33, (size_t)((w + 1) / 2) * 2 * (ten ? 2 : 1));
    char what[64]; snprintf(what, sizeof what, "Chromium's clear");
    bool ok = one(&s, whole(&s), &d, whole(&d), false, what);
    /* and stated directly, without the plain implementation: every picture byte 0, every other byte untouched */
    size_t bps = ten ? 2 : 1, bad = 0;
    for (size_t i = 0; i < d.total; i++) {
        long off = (long)i - GUARD;
        bool pic = false;
        if (off >= 0 && (size_t)off < d.im.uv_offset) pic = (size_t)off / d.im.pitch < (size_t)h && (size_t)off % d.im.pitch < (size_t)w * bps;
        else if (off >= 0 && i < d.total - GUARD)
            pic = ((size_t)off - d.im.uv_offset) / d.im.pitch < (size_t)((h + 1) / 2) && ((size_t)off - d.im.uv_offset) % d.im.pitch < (size_t)((w + 1) / 2) * 2 * bps;
        if (d.mem[i] != (pic ? 0 : SENT)) bad++;
    }
    verdict(ok && bad == 0, "Chromium's clear %dx%d %s: the picture is all zero and nothing else changed (%zu wrong bytes)", w, h, ten ? "P010" : "NV12", bad);
    free(s.mem); free(d.mem);
}

static void pair(int sw, int sh, RkVppRect sr, int dw, int dh, RkVppRect dr, bool fill, const char *what) {
    for (int k = 0; k < 4; k++) {
        Img s = mk_own(sw, sh, k & 1), d = mk_own(dw, dh, k & 2);
        noise(&s);
        one(&s, sr, &d, dr, fill, what);
        free(s.mem); free(d.mem);
    }
}
#define R(x, y, w, h) ((RkVppRect){ (x), (y), (w), (h) })

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");

    /* 1. Chromium's clear, the sizes it meets: 16:9 ladders, a width that is not a multiple of 16, odd sizes */
    static const int sz[][2] = { {3840,2160}, {2560,1440}, {1920,1080}, {1280,720}, {854,480}, {640,360}, {426,240},
                                 {256,144}, {2970,2160}, {4096,2304}, {16,16}, {17,17}, {853,479}, {1,1} };
    for (unsigned i = 0; i < sizeof sz / sizeof sz[0]; i++)
        for (int ten = 0; ten < 2; ten++) chromium_clear(sz[i][0], sz[i][1], ten);

    /* 2. copies, scaling both ways, odd sizes and origins, part of a picture into part of another */
    pair(1920, 1080, R(0, 0, 1920, 1080), 1920, 1080, R(0, 0, 1920, 1080), false, "copy");
    pair(1920, 1080, R(0, 0, 1920, 1080),  640,  360, R(0, 0,  640,  360), false, "down 3:1");
    pair(1280,  720, R(0, 0, 1280,  720),  854,  480, R(0, 0,  854,  480), false, "down, no whole ratio");
    pair( 640,  360, R(0, 0,  640,  360), 1280,  720, R(0, 0, 1280,  720), false, "up 1:2");
    pair( 640,  360, R(0, 0,  640,  360),  960,  540, R(0, 0,  960,  540), false, "up 2:3");
    pair( 853,  479, R(0, 0,  853,  479),  853,  479, R(0, 0,  853,  479), false, "copy, odd size");
    pair( 853,  479, R(0, 0,  853,  479),  427,  241, R(0, 0,  427,  241), false, "down, odd sizes");
    pair( 320,  240, R(16, 8, 128, 96),    320,  240, R(32, 64, 128, 96),  false, "copy of a part");
    pair( 320,  240, R(17, 9, 127, 95),    320,  240, R(33, 65, 127, 95),  false, "copy of a part, odd origin and size");
    pair( 320,  240, R(17, 9, 127, 95),    640,  480, R(101, 57, 333, 211), true, "part into part, scaled, outside filled");
    pair( 320,  240, R(0, 0, 320, 240),    640,  480, R(0, 0, 640, 240),   true,  "upper half only, outside filled");
    pair( 320,  240, R(0, 0, 320, 120),    320,  240, R(0, 0, 320, 240),   false, "same width, twice the height");
    pair( 320,  240, R(0, 0, 320, 240),    320,  120, R(0, 0, 320, 120),   false, "same width, half the height");
    pair( 320,  240, R(8, 4, 100, 30),     320,  240, R(20, 10, 100, 91),  true,  "a part, same width, three times as tall, outside filled");
    pair(  16,   16, R(0, 0, 16, 16),     1920, 1080, R(0, 0, 1920, 1080), false, "a 16x16 picture that is NOT uniform");
    pair(   1,    1, R(0, 0, 1, 1),         64,   64, R(0, 0, 64, 64),     false, "one sample over everything");
    pair(  64,   64, R(0, 0, 64, 64),        1,    1, R(0, 0, 1, 1),       false, "everything into one sample");

    /* 3. buffers that end before their picture does (a client's dma-buf with a short chroma plane, see
          surface_import): nothing may be written past them, and a short source repeats its last row */
    for (int k = 0; k < 4; k++) {
        Img s = mk(640, 360, k & 1, (size_t)704 * ((k & 1) ? 2 : 1), 368, 368, 184);
        Img d = mk(640, 360, k & 2, (size_t)640 * ((k & 2) ? 2 : 1), 360, 200, 90);    /* room for 200 rows, 90 chroma rows */
        noise(&s);
        one(&s, whole(&s), &d, whole(&d), false, "destination with room for 200 of 360 rows");
        Img s2 = mk(640, 360, k & 1, (size_t)640 * ((k & 1) ? 2 : 1), 360, 100, 50);   /* a source that ends early */
        Img d2 = mk_own(640, 360, k & 2);
        noise(&s2);
        one(&s2, whole(&s2), &d2, whole(&d2), false, "source with 100 of 360 rows");
        Img d3 = mk(640, 360, k & 2, (size_t)600 * ((k & 2) ? 2 : 1), 360, 360, 180);  /* a pitch narrower than the picture */
        one(&s, whole(&s), &d3, whole(&d3), true, "destination pitch narrower than the picture");
        free(s.mem); free(d.mem); free(s2.mem); free(d2.mem); free(d3.mem);
    }

    /* 4. random pictures, layouts and rectangles */
    for (int n = 0; n < 4000; n++) {
        int sw = rnd_in(1, 97), sh = rnd_in(1, 61), dw = rnd_in(1, 97), dh = rnd_in(1, 61);
        bool st = rnd() & 1, dt = rnd() & 1;
        int svs = sh + rnd_in(0, 5), dvs = dh + rnd_in(0, 5);
        Img s = mk(sw, sh, st, (size_t)(sw + rnd_in(0, 9)) * (st ? 2 : 1) + (size_t)rnd_in(0, 3), svs,
                   rnd_in(0, 7) ? svs : rnd_in(1, svs), rnd_in(0, 7) ? (svs + 1) / 2 : rnd_in(0, (svs + 1) / 2));
        Img d = mk(dw, dh, dt, (size_t)(dw + rnd_in(0, 9)) * (dt ? 2 : 1) + (size_t)rnd_in(0, 3), dvs,
                   rnd_in(0, 7) ? dvs : rnd_in(1, dvs), rnd_in(0, 7) ? (dvs + 1) / 2 : rnd_in(0, (dvs + 1) / 2));
        noise(&s);
        RkVppRect sr, dr;
        sr.w = rnd_in(1, sw); sr.h = rnd_in(1, sh); sr.x = rnd_in(0, sw - sr.w); sr.y = rnd_in(0, sh - sr.h);
        dr.w = rnd_in(1, dw); dr.h = rnd_in(1, dh); dr.x = rnd_in(0, dw - dr.w); dr.y = rnd_in(0, dh - dr.h);
        if (!rk_vpp_rect_ok(&s.im, sr) || !rk_vpp_rect_ok(&d.im, dr)) verdict(false, "random case %d: a rectangle inside its picture was refused", n);
        else one(&s, sr, &d, dr, rnd() & 1, "random");
        free(s.mem); free(d.mem);
    }

    /* 5. the rectangle check */
    {
        Img g = mk_own(640, 360, false);
        static const struct { RkVppRect r; bool ok; } t[] = {
            { {0, 0, 640, 360}, true }, { {639, 359, 1, 1}, true }, { {0, 0, 641, 360}, false }, { {0, 0, 640, 361}, false },
            { {1, 0, 640, 360}, false }, { {0, 1, 640, 360}, false }, { {-1, 0, 10, 10}, false }, { {0, -1, 10, 10}, false },
            { {0, 0, 0, 10}, false }, { {0, 0, 10, 0}, false }, { {640, 0, 1, 1}, false }, { {0, 0, 0x7fffffff, 1}, false },
            { {0x7fffffff, 0, 1, 1}, false } };
        for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
            verdict(rk_vpp_rect_ok(&g.im, t[i].r) == t[i].ok, "rectangle [%d,%d %dx%d] of 640x360 %s", t[i].r.x, t[i].r.y, t[i].r.w, t[i].r.h, t[i].ok ? "accepted" : "refused");
        free(g.mem);
    }

    /* 6. the background colour: greys exact in both matrices, primaries within 1 of the real-number formula */
    {
        static const double kr[2] = { 0.2126, 0.299 }, kb[2] = { 0.0722, 0.114 };
        static const uint32_t col[] = { 0xff000000, 0xffffffff, 0xff808080, 0x00000000, 0xffff0000, 0xff00ff00, 0xff0000ff,
                                        0xffffff00, 0xff00ffff, 0xffff00ff, 0xff123456, 0xfffedcba, 0xff010101, 0xfffefefe };
        for (int m = 0; m < 2; m++)
            for (unsigned i = 0; i < sizeof col / sizeof col[0]; i++) {
                uint8_t y, cb, cr;
                rk_vpp_argb_to_yuv(col[i], m == 1, &y, &cb, &cr);
                double r = ((col[i] >> 16) & 0xff) / 255.0, g = ((col[i] >> 8) & 0xff) / 255.0, b = (col[i] & 0xff) / 255.0;
                double yy = kr[m] * r + (1 - kr[m] - kb[m]) * g + kb[m] * b;
                double wy = 16 + 219 * yy, wcb = 128 + 224 * (b - yy) / (2 * (1 - kb[m])), wcr = 128 + 224 * (r - yy) / (2 * (1 - kr[m]));
                bool grey = ((col[i] >> 16) & 0xff) == ((col[i] >> 8) & 0xff) && ((col[i] >> 8) & 0xff) == (col[i] & 0xff);
                bool ok = y - wy <= 1.0 && wy - y <= 1.0 && cb - wcb <= 1.0 && wcb - cb <= 1.0 && cr - wcr <= 1.0 && wcr - cr <= 1.0 &&
                          (!grey || (cb == 128 && cr == 128));
                verdict(ok, "background 0x%08x as %s: Y %u Cb %u Cr %u (the formula gives %.2f %.2f %.2f)", col[i], m ? "BT.601" : "BT.709", y, cb, cr, wy, wcb, wcr);
            }
        uint8_t y, cb, cr;
        rk_vpp_argb_to_yuv(0xff000000, false, &y, &cb, &cr);
        verdict(y == 16 && cb == 128 && cr == 128, "opaque black is Y 16, Cb 128, Cr 128");
    }

    /* 7. how long Chromium's clear takes here (information, not a check) */
    for (int ten = 0; ten < 2; ten++) {
        Img s = mk_own(16, 16, false), d = mk_own(3840, 2160, ten);
        memset(s.im.base, 0, s.total - 2 * GUARD);
        struct timespec a, b;
        long best = -1;
        for (int k = 0; k < 5; k++) {
            clock_gettime(CLOCK_MONOTONIC, &a);
            rk_vpp_blit(&s.im, whole(&s), &d.im, whole(&d));
            clock_gettime(CLOCK_MONOTONIC, &b);
            long us = (long)((b.tv_sec - a.tv_sec) * 1000000L + (b.tv_nsec - a.tv_nsec) / 1000);
            if (best < 0 || us < best) best = us;
        }
        printf("info: the 16x16 clear over 3840x2160 %s takes %ld us on this machine (best of 5)\n", ten ? "P010" : "NV12", best);
        free(s.mem); free(d.mem);
    }

    printf("%s: %d failure%s in %d checks\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s", cases);
    return failures ? 1 : 0;
}
