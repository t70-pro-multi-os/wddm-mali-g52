// SPDX-License-Identifier: GPL-2.0
#include "../host/vdec_mmio_decode.h"

#include <assert.h>
#include <stdio.h>

static void check(uint32_t word, const uint64_t x[31], uint64_t address,
		  unsigned rt, int write, int writeback)
{
	struct vdec_mmio_access a;

	assert(vdec_mmio_decode(word, x, &a));
	assert(a.address == address && a.rn == 8 && a.rt == rt);
	assert(a.write == write && a.writeback == writeback);
}

int main(void)
{
	struct vdec_mmio_access a;
	uint64_t x[31] = { [1] = UINT64_C(0xabcdef0000000004), [8] = 0x2000 };
	static const uint32_t unsupported[] = {
		0xf940f514u, /* 64-bit LDR */
		0x79400114u, /* halfword LDR */
		0x39400114u, /* byte LDR */
		0xb9800114u, /* LDRSW */
		0xb8490514u, /* post-index LDR */
		0xb8090d14u, /* pre-index STR */
		0xb8615906u, /* scaled UXTW index */
		0xb8617906u, /* scaled 64-bit index */
		0xb861c906u, /* SXTW index */
		0xb861e906u, /* SXTX index */
		0xb8490d08u, /* overlapping LDR and writeback */
		0xb94003e0u, /* SP base */
		0x29400114u, /* paired load */
	};

	check(0xb8214902u, x, 0x2004, 2, 1, 0); /* H264 VLD write */
	check(0xb8614906u, x, 0x2004, 6, 0, 0); /* H264 VLD read */
	check(0xb940f514u, x, 0x20f4, 20, 0, 0);
	check(0xb9010909u, x, 0x2108, 9, 1, 0);
	check(0xb8490d14u, x, 0x2090, 20, 0, 1); /* H264 reset read */
	check(0xb85fcd14u, x, 0x1ffc, 20, 0, 1);
	check(0xb900011fu, x, 0x2000, 31, 1, 0); /* WZR source */
	check(0xb87f4906u, x, 0x2000, 6, 0, 0); /* WZR index */
	check(0xb8616906u, x, UINT64_C(0xabcdef0000002004), 6, 0, 0); /* the whole Xm */
	check(0xb87f6906u, x, 0x2000, 6, 0, 0); /* XZR index */
	x[7] = 0x3dc;
	check(0xb8276904u, x, 0x23dc, 4, 1, 0); /* H264_HAL_SetPRefPicListReg write */

	for (unsigned i = 0; i < sizeof(unsupported) / sizeof(*unsupported); i++)
		assert(!vdec_mmio_decode(unsupported[i], x, &a));

	x[1] = 3;
	assert(!vdec_mmio_decode(0xb8214902u, x, &a));
	x[8] = UINT64_MAX - 3;
	assert(!vdec_mmio_decode(0xb940f514u, x, &a));
	x[8] = 0;
	assert(!vdec_mmio_decode(0xb85fcd14u, x, &a));

	puts("VDEC MMIO word decoder: PASS");
	return 0;
}
