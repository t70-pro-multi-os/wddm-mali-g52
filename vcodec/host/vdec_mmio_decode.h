/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VCH_VDEC_MMIO_DECODE_H
#define VCH_VDEC_MMIO_DECODE_H

#include <stdint.h>

struct vdec_mmio_access {
	uint64_t address;
	unsigned rn, rt;
	int write, writeback;
};

/* Scalar word accesses observed in the pinned VDEC HAL:
 *   LDR/STR Wt, [Xn, #imm12 * 4]  (direct accesses in H264_HAL_ResetHW)
 *   LDR/STR Wt, [Xn, Wm, UXTW]   (H264/H265 VLD accessors)
 *   LDR/STR Wt, [Xn, Xm]         (H264_HAL_SetPRefPicListReg)
 *   LDR Wt, [Xn, #simm9]!        (H264_HAL_ResetHW)
 * Reject other encodings and SP as a base. Register 31 as a data operand
 * is WZR, and as an offset operand is zero.
 */
static inline int vdec_mmio_decode(uint32_t word, const uint64_t x[31],
				   struct vdec_mmio_access *access)
{
	struct vdec_mmio_access a = {
		.rn = (word >> 5) & 31u,
		.rt = word & 31u,
	};
	uint64_t base, offset;
	int subtract = 0;

	if (a.rn == 31)
		return 0;
	base = x[a.rn];

	switch (word & 0xffc00000u) {
	case 0xb9000000u:
	case 0xb9400000u:
		a.write = !(word & 0x00400000u);
		offset = ((word >> 10) & 0xfffu) * 4u;
		break;
	default:
		if ((word & 0xffa0dc00u) == 0xb8204800u) {
			unsigned rm = (word >> 16) & 31u;

			a.write = !(word & 0x00400000u);
			offset = rm == 31 ? 0 : word & 0x2000u ? x[rm] : (uint32_t)x[rm];
		} else if ((word & 0xffe00c00u) == 0xb8400c00u) {
			unsigned imm9 = (word >> 12) & 0x1ffu;

			if (a.rn == a.rt)
				return 0; /* overlapping load and writeback */
			a.writeback = 1;
			subtract = imm9 >= 0x100u;
			offset = subtract ? 0x200u - imm9 : imm9;
		} else {
			return 0;
		}
		break;
	}

	if (subtract ? base < offset : base > UINT64_MAX - offset)
		return 0;
	a.address = subtract ? base - offset : base + offset;
	if (a.address & 3u)
		return 0;
	*access = a;
	return 1;
}

#endif
