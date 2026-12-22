// SPDX-License-Identifier: GPL-2.0
/* The VDEC register policy: aligned words in the pages the stock library
 * uses, and the writes it makes there. */
#include <assert.h>
#include <stdio.h>
#include "vdec_mmio.h"

static void page_boundaries(void)
{
	static const uint32_t offsets[] = {
		0x00000, 0x20000, 0x21000, 0x22000, 0x23000, 0x24000,
		0x25000, 0x26000, 0x27000, 0x28000, 0x29000, 0x2f000,
	};

	assert(VCU_VDEC_MMIO_PAGE_COUNT == sizeof(offsets) / sizeof(offsets[0]));
	assert(VCU_VDEC_MMIO_PAGE_BYTES == 0x1000u);
	assert(VCU_VDEC_MMIO_PAGE_BASE == 0 && VCU_VDEC_MMIO_PAGE_VLD == 1 &&
	       VCU_VDEC_MMIO_PAGE_MC == 2 && VCU_VDEC_MMIO_PAGE_AVC_VLD == 3 &&
	       VCU_VDEC_MMIO_PAGE_MV == 4 && VCU_VDEC_MMIO_PAGE_PP == 5);
	assert(VCU_VDEC_MMIO_PAGE_MISC0 == 6 && VCU_VDEC_MMIO_PAGE_MISC1 == 7 &&
	       VCU_VDEC_MMIO_PAGE_MISC2 == 8 && VCU_VDEC_MMIO_PAGE_MISC3 == 9 &&
	       VCU_VDEC_MMIO_PAGE_UFO == 10 && VCU_VDEC_MMIO_PAGE_SYS == 11);

	for (unsigned i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; i++)
		assert(vcu_vdec_mmio_pages[i] * VCU_VDEC_MMIO_PAGE_BYTES == offsets[i]);

	/* Sweep the whole VCU aperture. Include the holes and larb4's page,
	 * 0x2e000. */
	assert(vcu_vdec_mmio_page(0x2e000) == -1 && vcu_vdec_mmio_page(0x2a000) == -1);
	for (uint32_t off = 0; off < 0x40000u; off += 4) {
		int expected = -1;

		for (unsigned i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; i++)
			if (off >= offsets[i] && off - offsets[i] < 0x1000u)
				expected = (int)i;
		assert(vcu_vdec_mmio_page(off) == expected);
		assert(vcu_vdec_mmio_access(off, 0, 0) == expected);
		assert(vcu_vdec_mmio_access(off, 0, 0xffffffffu) == expected);
		if (expected == VCU_VDEC_MMIO_PAGE_SYS && off != 0x2f000 && off != 0x2f018)
			expected = -1;
		assert(vcu_vdec_mmio_write(off, 1) == expected);
		if (off == 0 || off == 0x60 || off == 0x2519c)
			expected = -1;
		assert(vcu_vdec_mmio_access(off, 1, 1) == expected);
	}
}

/* What each stock codec writes to the words that others write too. */
static void shared_words(void)
{
	/* HEVC clears 0x250a4 and sets bit 20; a VP9 frame shown again does the
	 * same with bit 0 set. Bit 4 is the interrupt's acknowledgement. */
	assert(vcu_vdec_mmio_access(0x250a4, 1, 0) == VCU_VDEC_MMIO_PAGE_MISC0);
	assert(vcu_vdec_mmio_access(0x250a4, 1, 0x100000) == VCU_VDEC_MMIO_PAGE_MISC0);
	assert(vcu_vdec_mmio_access(0x250a4, 1, 0x100001) == VCU_VDEC_MMIO_PAGE_MISC0);
	assert(vcu_vdec_mmio_access(0x250a4, 1, 0x10) == -1);
	assert(vcu_vdec_mmio_access(0x250a4, 1, 0x11) == -1);
	/* The clock and +0x18 are set, never cleared. */
	assert(vcu_vdec_mmio_access(0x2f000, 1, 0) == -1 && vcu_vdec_mmio_access(0x2f018, 1, 0) == -1);
	assert(vcu_vdec_mmio_access(0x2f000, 1, 0x101) == -1 && vcu_vdec_mmio_access(0x2f004, 1, 1) == -1);
}

static void rejected_offsets(void)
{
	static const uint32_t offsets[] = {
		1, 2, 3, 0xffd, 0xffe, 0xfff, 0x20001, 0x250a5, 0x2519d, 0x2ffff,
		0x40000, 0x40004, 0x100000, 0x120000, 0x16000000, 0xfffffffcu, 0xffffffffu,
	};

	for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		assert(vcu_vdec_mmio_page(offsets[i]) == -1);
		assert(vcu_vdec_mmio_access(offsets[i], 0, 1) == -1);
		assert(vcu_vdec_mmio_access(offsets[i], 1, 1) == -1);
	}
	assert(vcu_vdec_mmio_access(0x20000, -1, 1) == -1);
	assert(vcu_vdec_mmio_access(0x20000, 2, 1) == -1);
}

int main(void)
{
	page_boundaries();
	shared_words();
	rejected_offsets();
	puts("VDEC MMIO page and CPU access policy passed");
	return 0;
}
