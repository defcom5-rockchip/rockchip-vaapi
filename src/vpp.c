/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Video processing: the pixel work of one blit (see vpp.h). */
#include <stdlib.h>
#include <string.h>

#include "vpp.h"

/* One plane as the loops see it.  A unit is what one position holds: a luma sample, or a Cb/Cr pair. */
typedef struct {
    uint8_t *p;
    size_t   pitch;
    int      bps;         /* bytes per sample: 1 (NV12) or 2 (P010) */
    int      comps;       /* samples per unit: 1 luma, 2 chroma */
    int      cols, rows;  /* units per row and rows the buffer has room for */
} Plane;

typedef struct { int o, n; } Span;       /* origin and length, in units */

static Plane luma_plane(const RkVppImage *im) {
    Plane pl = { im->base, im->pitch, im->ten ? 2 : 1, 1, 0, im->rows };
    pl.cols = (int)(im->pitch / (size_t)pl.bps);
    if (pl.cols > im->width) pl.cols = im->width;
    if (pl.rows > im->height) pl.rows = im->height;
    return pl;
}

static Plane chroma_plane(const RkVppImage *im) {
    Plane pl = { im->base + im->uv_offset, im->pitch, im->ten ? 2 : 1, 2, 0, im->uv_rows };
    pl.cols = (int)(im->pitch / (size_t)(2 * pl.bps));
    if (pl.cols > (im->width + 1) / 2) pl.cols = (im->width + 1) / 2;
    if (pl.rows > (im->height + 1) / 2) pl.rows = (im->height + 1) / 2;
    return pl;
}

static Span chroma_span(int o, int n) { Span s = { o / 2, (o + n + 1) / 2 - o / 2 }; return s; }

/* the source unit under the centre of destination unit i (of d.n) */
static int map_unit(Span s, Span d, int i) { return s.o + (int)(((int64_t)(2 * i + 1) * s.n) / (2 * (int64_t)d.n)); }

/* One row: n destination units from the source row, through the column map. */
static void map_row(const uint8_t *s, int sbps, uint8_t *d, int dbps, const int *map, int n, int comps) {
    size_t k = (size_t)comps, cnt = (size_t)n;
    if (sbps == 1 && dbps == 1) {
        if (k == 1) for (size_t i = 0; i < cnt; i++) d[i] = s[map[i]];
        else for (size_t i = 0; i < cnt; i++) { size_t m = (size_t)map[i]; d[2 * i] = s[2 * m]; d[2 * i + 1] = s[2 * m + 1]; }
    } else if (sbps == 2 && dbps == 2) {
        for (size_t i = 0; i < cnt; i++) memcpy(d + i * 2 * k, s + (size_t)map[i] * 2 * k, 2 * k);
    } else if (sbps == 1) {                       /* 8-bit into P010: the sample is the word's high byte */
        for (size_t i = 0; i < cnt; i++)
            for (size_t c = 0; c < k; c++) {
                d[(i * k + c) * 2]     = 0;
                d[(i * k + c) * 2 + 1] = s[(size_t)map[i] * k + c];
            }
    } else {                                      /* P010 into 8-bit: the word's high byte */
        for (size_t i = 0; i < cnt; i++)
            for (size_t c = 0; c < k; c++)
                d[i * k + c] = s[((size_t)map[i] * k + c) * 2 + 1];
    }
}

/* the source row under destination row i (of d.n); a source buffer that ends early repeats its last row */
static int src_row(const Plane *s, Span sy, Span dy, int i) { int r = map_unit(sy, dy, i); return r < s->rows ? r : s->rows - 1; }

/* One plane of a blit.
   Where the pixels live decides how this is written.  On the board a surface's buffer is mapped write-combined: the
   driver's own come from MPP's uncached heap, a client's from the GPU's allocator.  Such memory takes whole rows of
   writes at full speed, but every read from it goes out to memory.  So the destination is only ever written, a row
   at a time and never read back, and a source row is read once, in one piece.  What is needed twice is kept in
   ordinary memory: `seg`, the part of a source row that a scaled row is picked from, and `line`, the finished row,
   written again for every destination row that maps to the same source row (Chromium's 16x16 clear of a 2160-row
   picture builds 16 rows and writes 2160). */
static bool scale_plane(const Plane *s, Span sx, Span sy, const Plane *d, Span dx, Span dy) {
    int x1 = dx.o + dx.n, y1 = dy.o + dy.n;
    if (x1 > d->cols) x1 = d->cols;               /* never past what the destination buffer holds */
    if (y1 > d->rows) y1 = d->rows;
    int nx = x1 - dx.o;
    if (nx <= 0 || y1 <= dy.o || s->cols <= 0 || s->rows <= 0 || sx.n <= 0 || sy.n <= 0) return true;

    size_t unit_s = (size_t)(s->bps * s->comps), unit_d = (size_t)(d->bps * d->comps);
    size_t row_bytes = (size_t)nx * unit_d;
    /* 1:1 across and one sample size: a row is a plain copy, as long as the source buffer holds all of it */
    bool straight = sx.n == dx.n && s->bps == d->bps && sx.o + nx <= s->cols;
    /* otherwise a row is picked unit by unit from units lo..hi of the source row; a column past what the source
       buffer holds reads its last one */
    int lo = sx.o < s->cols ? sx.o : s->cols - 1;
    int hi = sx.o + sx.n - 1 < s->cols ? sx.o + sx.n - 1 : s->cols - 1;
    size_t seg_bytes = (size_t)(hi - lo + 1) * unit_s;
    uint8_t *line = malloc(row_bytes);
    uint8_t *seg  = straight ? NULL : malloc(seg_bytes);
    int     *map  = straight ? NULL : malloc((size_t)nx * sizeof *map);
    if (!line || (!straight && (!seg || !map))) { free(line); free(seg); free(map); return false; }
    if (!straight)
        for (int i = 0; i < nx; i++) {
            int v = map_unit(sx, dx, i);
            map[i] = (v < hi ? v : hi) - lo;
        }
    int held = -1;                                /* the source row `line` holds */
    for (int y = dy.o; y < y1; y++) {
        int sr = src_row(s, sy, dy, y - dy.o);
        uint8_t *drow = d->p + (size_t)y * d->pitch + (size_t)dx.o * unit_d;
        if (sr != held) {
            const uint8_t *srow = s->p + (size_t)sr * s->pitch;
            if (straight && !(y + 1 < y1 && src_row(s, sy, dy, y + 1 - dy.o) == sr)) {
                memcpy(drow, srow + (size_t)sx.o * unit_s, row_bytes);          /* needed once: source to destination */
                continue;
            }
            if (straight) memcpy(line, srow + (size_t)sx.o * unit_s, row_bytes);
            else {
                memcpy(seg, srow + (size_t)lo * unit_s, seg_bytes);
                map_row(seg, s->bps, line, d->bps, map, nx, d->comps);
            }
            held = sr;
        }
        memcpy(drow, line, row_bytes);
    }
    free(line); free(seg); free(map);
    return true;
}

bool rk_vpp_rect_ok(const RkVppImage *im, RkVppRect r) {
    return r.w > 0 && r.h > 0 && r.x >= 0 && r.y >= 0 && r.x <= im->width - r.w && r.y <= im->height - r.h;
}

bool rk_vpp_blit(const RkVppImage *src, RkVppRect sr, const RkVppImage *dst, RkVppRect dr) {
    Plane sl = luma_plane(src), dl = luma_plane(dst), sc = chroma_plane(src), dc = chroma_plane(dst);
    Span sx = { sr.x, sr.w }, sy = { sr.y, sr.h }, dx = { dr.x, dr.w }, dy = { dr.y, dr.h };
    if (!scale_plane(&sl, sx, sy, &dl, dx, dy)) return false;
    return scale_plane(&sc, chroma_span(sr.x, sr.w), chroma_span(sr.y, sr.h),
                       &dc, chroma_span(dr.x, dr.w), chroma_span(dr.y, dr.h));
}

/* units [x0, x1) of rows [y0, y1) get one value.  Written from a block of ordinary memory holding the value over and
   over: a destination row is not read back to make the next (see scale_plane). */
static void fill_units(const Plane *d, int x0, int x1, int y0, int y1, const uint8_t *unit) {
    if (x1 > d->cols) x1 = d->cols;
    if (y1 > d->rows) y1 = d->rows;
    if (x0 >= x1 || y0 >= y1) return;
    size_t ub = (size_t)(d->bps * d->comps), bytes = (size_t)(x1 - x0) * ub;
    uint8_t block[1024];                          /* a whole number of units: a unit is 1, 2 or 4 bytes */
    for (size_t i = 0; i < sizeof block; i += ub) memcpy(block + i, unit, ub);
    for (int y = y0; y < y1; y++) {
        uint8_t *row = d->p + (size_t)y * d->pitch + (size_t)x0 * ub;
        for (size_t at = 0; at < bytes; at += sizeof block)
            memcpy(row + at, block, bytes - at < sizeof block ? bytes - at : sizeof block);
    }
}

static void fill_outside(const Plane *d, Span x, Span y, const uint8_t *unit) {
    fill_units(d, 0, d->cols, 0, y.o, unit);                        /* above */
    fill_units(d, 0, d->cols, y.o + y.n, d->rows, unit);            /* below */
    fill_units(d, 0, x.o, y.o, y.o + y.n, unit);                    /* left */
    fill_units(d, x.o + x.n, d->cols, y.o, y.o + y.n, unit);        /* right */
}

void rk_vpp_fill_outside(const RkVppImage *dst, RkVppRect dr, uint8_t y, uint8_t cb, uint8_t cr) {
    Plane dl = luma_plane(dst), dc = chroma_plane(dst);
    Span lx = { dr.x, dr.w }, ly = { dr.y, dr.h };
    uint8_t lu[2], cu[4];
    if (dst->ten) { lu[0] = 0; lu[1] = y; cu[0] = 0; cu[1] = cb; cu[2] = 0; cu[3] = cr; }
    else          { lu[0] = y; cu[0] = cb; cu[1] = cr; }
    fill_outside(&dl, lx, ly, lu);
    fill_outside(&dc, chroma_span(dr.x, dr.w), chroma_span(dr.y, dr.h), cu);
}

void rk_vpp_argb_to_yuv(uint32_t argb, bool bt601, uint8_t *y, uint8_t *cb, uint8_t *cr) {
    int r = (int)((argb >> 16) & 0xff), g = (int)((argb >> 8) & 0xff), b = (int)(argb & 0xff);
    /* 8-bit limited range; each chroma row of coefficients sums to 0, so a grey has Cb = Cr = 128 exactly */
    if (bt601) {
        *y  = (uint8_t)(16 + (( 66 * r + 129 * g +  25 * b + 128) >> 8));
        *cb = (uint8_t)((-38 * r -  74 * g + 112 * b + 128 + (128 << 8)) >> 8);
        *cr = (uint8_t)((112 * r -  94 * g -  18 * b + 128 + (128 << 8)) >> 8);
    } else {
        *y  = (uint8_t)(16 + (( 47 * r + 157 * g +  16 * b + 128) >> 8));
        *cb = (uint8_t)((-26 * r -  86 * g + 112 * b + 128 + (128 << 8)) >> 8);
        *cr = (uint8_t)((112 * r - 102 * g -  10 * b + 128 + (128 << 8)) >> 8);
    }
}
