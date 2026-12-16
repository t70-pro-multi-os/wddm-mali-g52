/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VCU_VDEC_MMIO_H
#define MTK_VCU_VDEC_MMIO_H

#include "mtkvcu_ioctl.h"

#define VCU_VDEC_MMIO_PAGE_BYTES 0x1000u
#define VCU_VDEC_MMIO_PAGE_COUNT 9u

enum vcu_vdec_mmio_page_index {
	VCU_VDEC_MMIO_PAGE_BASE,
	VCU_VDEC_MMIO_PAGE_VLD,
	VCU_VDEC_MMIO_PAGE_MC,
	VCU_VDEC_MMIO_PAGE_MV,
	VCU_VDEC_MMIO_PAGE_MISC0,
	VCU_VDEC_MMIO_PAGE_MISC1,
	VCU_VDEC_MMIO_PAGE_MISC2,
	VCU_VDEC_MMIO_PAGE_MISC3,
	VCU_VDEC_MMIO_PAGE_SYS,
};

/* Page numbers relative to the VDEC aperture. The codec DT subresources
 * and the existing GCE window policy leave the larb and gaps out. */
static const uint8_t vcu_vdec_mmio_pages[VCU_VDEC_MMIO_PAGE_COUNT] = {
	[VCU_VDEC_MMIO_PAGE_BASE] = 0,
	[VCU_VDEC_MMIO_PAGE_VLD] = 0x20,
	[VCU_VDEC_MMIO_PAGE_MC] = 0x21,
	[VCU_VDEC_MMIO_PAGE_MV] = 0x23,
	[VCU_VDEC_MMIO_PAGE_MISC0] = 0x25,
	[VCU_VDEC_MMIO_PAGE_MISC1] = 0x26,
	[VCU_VDEC_MMIO_PAGE_MISC2] = 0x27,
	[VCU_VDEC_MMIO_PAGE_MISC3] = 0x28,
	[VCU_VDEC_MMIO_PAGE_SYS] = 0x2f,
};

static __inline int vcu_vdec_mmio_page(uint32_t offset)
{
	uint32_t page = offset / VCU_VDEC_MMIO_PAGE_BYTES;

	if (offset & 3u)
		return -1;
	for (unsigned i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; i++)
		if (page == vcu_vdec_mmio_pages[i])
			return (int)i;
	return -1;
}

/* CPU access is stricter than the GCE packet policy. The kernel owns the
 * SYS clock controls and the completion protocol in codec_irq_core.c. */
static __inline int vcu_vdec_mmio_access(uint32_t offset, int write)
{
	int page = vcu_vdec_mmio_page(offset);

	if (page < 0 || (write != 0 && write != 1))
		return -1;
	if (!write)
		return page;
	if (page == VCU_VDEC_MMIO_PAGE_SYS)
		return -1;
	switch (offset) {
	case 0x00000u: /* BASE active status */
	case 0x00060u: /* BASE MCORE mode selector */
	case 0x250a4u: /* MISC completion and IRQ acknowledgement */
	case 0x2519cu: /* MISC CRC pending status */
		return -1;
	default:
		return page;
	}
}

#endif
