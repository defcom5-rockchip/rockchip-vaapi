/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Video processing (VAProfileNone / VAEntrypointVideoProc): the pixel work of one blit, on the CPU.
 *
 * A blit takes a rectangle of one NV12 or P010 picture and writes it, scaled, into a rectangle of another.  These
 * functions know nothing about VA surfaces, MPP or dma-bufs: they get two picture layouts and two rectangles, so
 * tests/vpp-blit-test.c runs them on any machine.  The surface side (which buffer, which locks, who may be reading
 * it) is vpp_blit() in rockchip_drv_video.c.
 *
 * What a blit is, exactly:
 *  - Scaling is nearest neighbour.  Destination sample i of n takes source sample (2i + 1) * m / (2n) of m, rounded
 *    down: the source sample under the centre of the destination sample.  1:1 is a plain copy.
 *  - Chroma (4:2:0, interleaved) is mapped the same way between the two rectangles' chroma footprints,
 *    [x / 2, (x + w + 1) / 2) by [y / 2, (y + h + 1) / 2).
 *  - 8-bit to 10-bit puts the sample in the high byte of the P010 word, 10-bit to 8-bit takes that byte.  No colour
 *    conversion: the samples are copied as they are.
 *  - No luma sample outside the destination rectangle is written and no chroma sample outside its chroma
 *    footprint, and nothing past what either buffer holds is touched (rows / uv_rows and the pitch bound both sides;
 *    a source index past the buffer reads its last sample).
 *  - The destination is only written, never read, and each source row that is used is read once, in one piece: on
 *    the board both are write-combined mappings, where a read is slow (see scale_plane in vpp.c).
 */
#ifndef RK_VPP_H
#define RK_VPP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *base;        /* luma row 0 */
    size_t   pitch;       /* bytes per row, both planes */
    size_t   uv_offset;   /* byte offset of the interleaved chroma plane */
    bool     ten;         /* P010 (little-endian uint16 per sample, 10 bits at the top), else NV12 */
    int      width;       /* the picture: luma samples per row */
    int      height;      /* the picture: rows */
    int      rows;        /* luma rows the buffer has room for */
    int      uv_rows;     /* chroma rows the buffer has room for */
} RkVppImage;

typedef struct { int x, y, w, h; } RkVppRect;

/* Is the rectangle a non-empty part of the picture? */
bool rk_vpp_rect_ok(const RkVppImage *im, RkVppRect r);

/* Blit src's rectangle sr into dst's rectangle dr.  Both must have passed rk_vpp_rect_ok.  false = out of memory
   (nothing or only part was written). */
bool rk_vpp_blit(const RkVppImage *src, RkVppRect sr, const RkVppImage *dst, RkVppRect dr);

/* Fill the part of dst's picture that lies outside dr with one colour (8-bit Y, Cb, Cr). */
void rk_vpp_fill_outside(const RkVppImage *dst, RkVppRect dr, uint8_t y, uint8_t cb, uint8_t cr);

/* A VA background colour (ARGB, alpha ignored) as limited-range Y, Cb, Cr; BT.709 coefficients, or BT.601 with
   bt601.  Black, white and the greys are the same in both. */
void rk_vpp_argb_to_yuv(uint32_t argb, bool bt601, uint8_t *y, uint8_t *cb, uint8_t *cr);

#endif
