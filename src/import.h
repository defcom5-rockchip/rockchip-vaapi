/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Imported surfaces: reading and checking the client's description of its dma-buf.
 *
 * vaCreateSurfaces with VASurfaceAttribMemoryType = DRM_PRIME_2 (VADRMPRIMESurfaceDescriptor) or DRM_PRIME
 * (VASurfaceAttribExternalBuffers) names a buffer of the client's that is to become the surface.  The functions here
 * turn either description into the three numbers the driver works with -- pitch, chroma offset, size -- and decide
 * whether the decode copy can write a picture in that layout.  They touch neither the fd nor MPP, so
 * tests/import-desc-test.c runs them on any machine.  The fd itself is checked in surface_import()
 * (rockchip_drv_video.c).
 */
#ifndef RK_IMPORT_H
#define RK_IMPORT_H

#include <stdbool.h>
#include <stdint.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

typedef struct {
    int      fd;          /* the client's fd */
    bool     ten;         /* P010, else NV12 */
    uint32_t pitch;       /* bytes per row, the same for both planes */
    uint32_t uv_offset;   /* byte offset of the interleaved chroma plane */
    uint64_t size;        /* the object size the client states (0 = not stated) */
    uint32_t desc_w, desc_h;   /* the picture size the descriptor itself states (0 = not stated) */
} RkImport;

#define RK_IMPORT_WHY 192   /* room for the reason of a refusal, for the log */

/* DRM_PRIME_2: one composed layer with two planes (NV12 / P010) or two layers with one plane each (R8 + GR88,
   R16 + GR32) -- the two forms vaExportSurfaceHandle hands out -- both planes in one object, linear. */
VAStatus rk_import_from_prime2(const VADRMPRIMESurfaceDescriptor *p, RkImport *im, char why[RK_IMPORT_WHY]);

/* DRM_PRIME: the older descriptor, one fd per surface in buffers[]; idx = which surface of the call. */
VAStatus rk_import_from_extbuf(const VASurfaceAttribExternalBuffers *e, unsigned idx, RkImport *im, char why[RK_IMPORT_WHY]);

/* Can the decode copy write a width x height picture in this layout?  It writes luma from byte 0 and interleaved
   chroma a whole number of rows further, both at one pitch.  Gives the surface's strides: hs in samples, vs in rows. */
VAStatus rk_import_layout(const RkImport *im, unsigned width, unsigned height, int *hs, int *vs, char why[RK_IMPORT_WHY]);

/* Bytes a picture of this height needs in the layout: every row up to the chroma plane, then one chroma row per two
   picture rows. */
uint64_t rk_import_need(const RkImport *im, unsigned height);

#endif
