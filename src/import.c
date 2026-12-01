/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Imported surfaces: reading and checking the client's description of its dma-buf (see import.h). */
#include <limits.h>
#include <stdio.h>

#include "import.h"

/* fourccs spelled out, never as hex literals (KI-3) */
#define IMP_FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define IMP_DRM_NV12   IMP_FOURCC('N','V','1','2')
#define IMP_DRM_P010   IMP_FOURCC('P','0','1','0')
#define IMP_DRM_R8     IMP_FOURCC('R','8',' ',' ')
#define IMP_DRM_GR88   IMP_FOURCC('G','R','8','8')
#define IMP_DRM_R16    IMP_FOURCC('R','1','6',' ')
#define IMP_DRM_GR1616 IMP_FOURCC('G','R','3','2')   /* 16-bit G and R = 32 bpp */

#define IMP_MOD_LINEAR   0ULL
#define IMP_MOD_INVALID  0x00ffffffffffffffULL        /* "no modifier stated": a plain linear buffer */

#define REFUSE(st, ...) do { snprintf(why, RK_IMPORT_WHY, __VA_ARGS__); return (st); } while (0)

VAStatus rk_import_from_prime2(const VADRMPRIMESurfaceDescriptor *p, RkImport *im, char why[RK_IMPORT_WHY])
{
    if (!p) REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "no descriptor");
    bool ten = p->fourcc == VA_FOURCC_P010;
    if (!ten && p->fourcc != VA_FOURCC_NV12)
        REFUSE(VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT, "fourcc 0x%x is neither NV12 nor P010", p->fourcc);
    if (p->num_objects < 1 || p->num_objects > 4 || p->num_layers < 1 || p->num_layers > 2)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "%u objects, %u layers", p->num_objects, p->num_layers);

    /* the two planes in order, whichever way they are spread over the layers */
    uint32_t obj[2] = {0, 0}, off[2] = {0, 0}, pitch[2] = {0, 0}, fmt[2] = {0, 0};
    unsigned np = 0;
    for (unsigned l = 0; l < p->num_layers; l++) {
        unsigned lp = p->layers[l].num_planes;
        if (lp < 1 || lp > 2 || np + lp > 2)
            REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "layer %u has %u planes (two planes in all are supported)", l, lp);
        for (unsigned k = 0; k < lp; k++, np++) {
            obj[np]   = p->layers[l].object_index[k];
            off[np]   = p->layers[l].offset[k];
            pitch[np] = p->layers[l].pitch[k];
            fmt[np]   = p->layers[l].drm_format;
        }
    }
    if (np != 2) REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "%u planes described, two are needed", np);

    bool fmt_ok = p->num_layers == 1
        ? fmt[0] == (ten ? IMP_DRM_P010 : IMP_DRM_NV12)
        : fmt[0] == (ten ? IMP_DRM_R16 : IMP_DRM_R8) && fmt[1] == (ten ? IMP_DRM_GR1616 : IMP_DRM_GR88);
    if (!fmt_ok)
        REFUSE(VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT, "layer formats 0x%x / 0x%x do not describe %s", fmt[0], fmt[1], ten ? "P010" : "NV12");
    if (obj[0] >= p->num_objects || obj[1] != obj[0])
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "planes in objects %u and %u of %u (one object is supported)", obj[0], obj[1], p->num_objects);
    uint64_t mod = p->objects[obj[0]].drm_format_modifier;
    if (mod != IMP_MOD_LINEAR && mod != IMP_MOD_INVALID)
        REFUSE(VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "format modifier 0x%llx (linear only)", (unsigned long long)mod);
    if (off[0] != 0 || pitch[0] != pitch[1])
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "luma offset %u, pitches %u / %u (luma at 0 and one pitch are needed)", off[0], pitch[0], pitch[1]);

    im->fd = p->objects[obj[0]].fd; im->ten = ten; im->pitch = pitch[0]; im->uv_offset = off[1];
    im->size = p->objects[obj[0]].size;
    im->desc_w = p->width; im->desc_h = p->height;
    return VA_STATUS_SUCCESS;
}

VAStatus rk_import_from_extbuf(const VASurfaceAttribExternalBuffers *e, unsigned idx, RkImport *im, char why[RK_IMPORT_WHY])
{
    if (!e) REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "no descriptor");
    bool ten = e->pixel_format == VA_FOURCC_P010;
    if (!ten && e->pixel_format != VA_FOURCC_NV12)
        REFUSE(VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT, "pixel format 0x%x is neither NV12 nor P010", e->pixel_format);
    if (e->flags & (VA_SURFACE_EXTBUF_DESC_PROTECTED | VA_SURFACE_EXTBUF_DESC_ENABLE_TILING))
        REFUSE(VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "protected or tiled buffer (flags 0x%x)", e->flags);
    if (e->num_planes != 2 || !e->buffers || idx >= e->num_buffers)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "%u planes, %u buffers for surface %u", e->num_planes, e->buffers ? e->num_buffers : 0u, idx + 1);
    if (e->offsets[0] != 0 || e->pitches[0] != e->pitches[1])
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "luma offset %u, pitches %u / %u (luma at 0 and one pitch are needed)", e->offsets[0], e->pitches[0], e->pitches[1]);
    /* buffers[] is uintptr_t; a value that is no fd must not be cut down to one (0x100000005 is not fd 5) */
    if (e->buffers[idx] > (uintptr_t)INT_MAX)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "buffer %u is 0x%llx, not a file descriptor", idx, (unsigned long long)e->buffers[idx]);

    im->fd = (int)e->buffers[idx]; im->ten = ten; im->pitch = e->pitches[0]; im->uv_offset = e->offsets[1];
    im->size = e->data_size;
    im->desc_w = e->width; im->desc_h = e->height;
    return VA_STATUS_SUCCESS;
}

uint64_t rk_import_need(const RkImport *im, unsigned height)
{
    return (uint64_t)im->uv_offset + (uint64_t)im->pitch * ((height + 1u) / 2u);
}

VAStatus rk_import_layout(const RkImport *im, unsigned width, unsigned height, int *hs, int *vs, char why[RK_IMPORT_WHY])
{
    unsigned bpp = im->ten ? 2 : 1;
    if (im->fd < 0 || width == 0 || height == 0 || width > 7680 || height > 4320)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "fd %d, %ux%u", im->fd, width, height);
    /* the descriptor's own picture size, when it states one, must cover the surface asked for: a buffer described
       as smaller than the surface contradicts the call (larger is fine: the surface is its top left part) */
    if ((im->desc_w && im->desc_w < width) || (im->desc_h && im->desc_h < height))
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "the descriptor describes a %ux%u buffer, the surface asked for is %ux%u", im->desc_w, im->desc_h, width, height);
    if (im->pitch == 0 || im->pitch % bpp || im->pitch / bpp < width)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "a pitch of %u bytes cannot hold %u %s samples a row", im->pitch, width, im->ten ? "16-bit" : "8-bit");
    if (im->uv_offset % im->pitch || im->uv_offset / im->pitch < height)
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "chroma offset %u is not %u or more whole rows of %u bytes", im->uv_offset, height, im->pitch);
    uint64_t h = im->pitch / bpp, v = im->uv_offset / im->pitch;
    if (h * v * 3 > (uint64_t)INT_MAX)             /* the rest of the driver does this arithmetic in int */
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "layout %llux%llu is too large", (unsigned long long)h, (unsigned long long)v);
    if (im->size && im->size < rk_import_need(im, height))
        REFUSE(VA_STATUS_ERROR_INVALID_PARAMETER, "the buffer is stated as %llu bytes, a %ux%u picture needs %llu",
               (unsigned long long)im->size, width, height, (unsigned long long)rk_import_need(im, height));
    *hs = (int)h; *vs = (int)v;
    return VA_STATUS_SUCCESS;
}
