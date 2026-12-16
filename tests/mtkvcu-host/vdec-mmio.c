// SPDX-License-Identifier: GPL-2.0
/* The CPU VDEC policy accepts aligned words in nine DT pages. */
#include <assert.h>
#include <stdio.h>
#include "vdec_mmio.h"

static void page_boundaries(void)
{
	static const uint32_t offsets[] = {
		0x00000, 0x20000, 0x21000, 0x23000,
		0x25000, 0x26000, 0x27000, 0x28000, 0x2f000,
	};

	assert(VCU_VDEC_MMIO_PAGE_COUNT == sizeof(offsets) / sizeof(offsets[0]));
	assert(VCU_VDEC_MMIO_PAGE_BYTES == 0x1000u);
	assert(VCU_VDEC_MMIO_PAGE_BASE == 0 && VCU_VDEC_MMIO_PAGE_VLD == 1 &&
	       VCU_VDEC_MMIO_PAGE_MC == 2 && VCU_VDEC_MMIO_PAGE_MV == 3);
	assert(VCU_VDEC_MMIO_PAGE_MISC0 == 4 && VCU_VDEC_MMIO_PAGE_MISC1 == 5 &&
	       VCU_VDEC_MMIO_PAGE_MISC2 == 6 && VCU_VDEC_MMIO_PAGE_MISC3 == 7 &&
	       VCU_VDEC_MMIO_PAGE_SYS == 8);

	for (unsigned i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; i++)
		assert(vcu_vdec_mmio_pages[i] * VCU_VDEC_MMIO_PAGE_BYTES == offsets[i]);

	/* Sweep the whole VCU aperture. Include the holes and larb4 page. */
	for (uint32_t off = 0; off < 0x40000u; off += 4) {
		int expected = -1;

		for (unsigned i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; i++)
			if (off >= offsets[i] && off - offsets[i] < 0x1000u)
				expected = (int)i;
		assert(vcu_vdec_mmio_page(off) == expected);
		assert(vcu_vdec_mmio_access(off, 0) == expected);
		if (expected == 8 || off == 0 || off == 0x60 || off == 0x250a4 || off == 0x2519c)
			expected = -1;
		assert(vcu_vdec_mmio_access(off, 1) == expected);
	}
}

static void rejected_offsets(void)
{
	static const uint32_t offsets[] = {
		1, 2, 3, 0xffd, 0xffe, 0xfff, 0x20001, 0x250a5, 0x2519d, 0x2ffff,
		0x40000, 0x40004, 0x100000, 0x120000, 0x16000000, 0xfffffffcu, 0xffffffffu,
	};

	for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		assert(vcu_vdec_mmio_page(offsets[i]) == -1);
		assert(vcu_vdec_mmio_access(offsets[i], 0) == -1);
		assert(vcu_vdec_mmio_access(offsets[i], 1) == -1);
	}
	assert(vcu_vdec_mmio_access(0x20000, -1) == -1);
	assert(vcu_vdec_mmio_access(0x20000, 2) == -1);
}

int main(void)
{
	page_boundaries();
	rejected_offsets();
	puts("VDEC MMIO page and CPU access policy passed");
	return 0;
}
