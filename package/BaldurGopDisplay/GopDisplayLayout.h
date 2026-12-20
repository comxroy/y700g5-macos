/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GOP_DISPLAY_LAYOUT_H
#define BALDUR_GOP_DISPLAY_LAYOUT_H

#include <stdint.h>

/* SM8850P (TB323FU) GOP panel contract.
 * The UEFI SimpleFbDxe console is left scanning out this range; the
 * IOMobileFramebufferLegacy backend maps it Write-Combine and copies each
 * IOSurface there: a8r8g8b8, 1904x3040, stride 7616 (1904 * 4) bytes. */
#define BALDUR_GOP_FB_PHYS        0xFC800000ULL
#define BALDUR_GOP_FB_APERTURE    0x2B00000ULL
#define BALDUR_GOP_PANEL_WIDTH    1904u
#define BALDUR_GOP_PANEL_HEIGHT   3040u
#define BALDUR_GOP_PANEL_STRIDE   7616u
#define BALDUR_GOP_PANEL_FORMAT   "a8r8g8b8"

#if BALDUR_GOP_PANEL_STRIDE != (BALDUR_GOP_PANEL_WIDTH * 4u)
#error "BALDUR GOP panel stride must be width * 4 (a8r8g8b8)"
#endif

/* Resolve the byte range occupied by one IOSurface plane in its backing
 * descriptor. IOSurface plane base is relative to the descriptor mapping. */
static inline int baldur_gop_plane_span(uint64_t base_offset, uint64_t stride,
                                         uint32_t height, uint64_t descriptor_bytes,
                                         uint64_t *out_offset, uint64_t *out_bytes)
{
    uint64_t span;

    if (height == 0u || stride == 0u || stride > UINT64_MAX / height) return 0;
    span = stride * height;
    if (base_offset > descriptor_bytes || span > descriptor_bytes - base_offset) return 0;
    if (out_offset) *out_offset = base_offset;
    if (out_bytes) *out_bytes = descriptor_bytes - base_offset;
    return 1;
}

/* The direct display path maps the complete descriptor and then starts the
 * DPU at the plane base. Keep the narrow hardware address conversion checked. */
static inline int baldur_gop_plane_iova(uint64_t iova, uint64_t base_offset,
                                         uint64_t descriptor_bytes, uint32_t *out_address)
{
    if (!out_address || iova == 0u || iova > UINT32_MAX ||
        base_offset >= descriptor_bytes || base_offset > UINT32_MAX - iova) return 0;
    *out_address = (uint32_t)(iova + base_offset);
    return 1;
}

#endif /* BALDUR_GOP_DISPLAY_LAYOUT_H */
