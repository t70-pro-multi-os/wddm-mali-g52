/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VCU_VDEC_MMIO_H
#define MTK_VCU_VDEC_MMIO_H

#include "mtkvcu_ioctl.h"

#define VCU_VDEC_MMIO_PAGE_BYTES 0x1000u
#define VCU_VDEC_MMIO_PAGE_COUNT 12u

enum vcu_vdec_mmio_page_index {
	VCU_VDEC_MMIO_PAGE_BASE,
	VCU_VDEC_MMIO_PAGE_VLD,
	VCU_VDEC_MMIO_PAGE_MC,
	VCU_VDEC_MMIO_PAGE_AVC_VLD,
	VCU_VDEC_MMIO_PAGE_MV,
	VCU_VDEC_MMIO_PAGE_PP,
	VCU_VDEC_MMIO_PAGE_MISC0,
	VCU_VDEC_MMIO_PAGE_MISC1,
	VCU_VDEC_MMIO_PAGE_MISC2,
	VCU_VDEC_MMIO_PAGE_MISC3,
	VCU_VDEC_MMIO_PAGE_UFO,
	VCU_VDEC_MMIO_PAGE_SYS,
};

/* Page numbers relative to the VDEC aperture: the codec node's register
 * resources, and the three pages the stock library uses besides
 * (libvcodecdrv_v3a.so: H264_HAL_WriteAVCVLD at 0x16022000,
 * H264_HAL_WritePP at 0x16024000, H265_HAL_WriteUFO at 0x16029000). The
 * larb at 0x1602e000 and the gaps stay closed. */
static const uint8_t vcu_vdec_mmio_pages[VCU_VDEC_MMIO_PAGE_COUNT] = {
	[VCU_VDEC_MMIO_PAGE_BASE] = 0,
	[VCU_VDEC_MMIO_PAGE_VLD] = 0x20,
	[VCU_VDEC_MMIO_PAGE_MC] = 0x21,
	[VCU_VDEC_MMIO_PAGE_AVC_VLD] = 0x22,
	[VCU_VDEC_MMIO_PAGE_MV] = 0x23,
	[VCU_VDEC_MMIO_PAGE_PP] = 0x24,
	[VCU_VDEC_MMIO_PAGE_MISC0] = 0x25,
	[VCU_VDEC_MMIO_PAGE_MISC1] = 0x26,
	[VCU_VDEC_MMIO_PAGE_MISC2] = 0x27,
	[VCU_VDEC_MMIO_PAGE_MISC3] = 0x28,
	[VCU_VDEC_MMIO_PAGE_UFO] = 0x29,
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

/* A write by the service, from the CPU or in a GCE packet. On the SYS page
 * the library sets +0, the clock that already runs, and +0x18, both to 1
 * (libvcodecdrv_v3a.so 0xb23ec, 0xb2948); the rest is SPM0's. */
static __inline int vcu_vdec_mmio_write(uint32_t offset, uint32_t value)
{
	int page = vcu_vdec_mmio_page(offset);

	if (page == VCU_VDEC_MMIO_PAGE_SYS && ((offset != 0x2f000u && offset != 0x2f018u) || value != 1))
		return -1;
	return page;
}

/* CPU access is stricter than a packet's: the kernel owns the completion
 * protocol in codec_irq_core.c. Bit 4 of 0x250a4 acknowledges the
 * interrupt; HEVC clears the word and sets its bit 20 before a picture. */
static __inline int vcu_vdec_mmio_access(uint32_t offset, int write, uint32_t value)
{
	if (write != 0 && write != 1)
		return -1;
	if (!write)
		return vcu_vdec_mmio_page(offset);
	if (offset == 0x00000u ||	/* BASE active status */
	    offset == 0x00060u ||	/* BASE MCORE mode selector */
	    offset == 0x2519cu ||	/* MISC CRC pending status */
	    (offset == 0x250a4u && (value & 0x10u)))
		return -1;
	return vcu_vdec_mmio_write(offset, value);
}

#endif
