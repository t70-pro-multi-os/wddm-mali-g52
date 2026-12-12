/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the made-up decoder (fakedec.c) writes at the start of both planes
 * of a frame buffer in place of a picture, for the AP side to check
 * (vcuhost --decode): which picture went into the frame, and the FNV-1a
 * hash of the bitstream it came from.
 */
#ifndef FAKEDEC_H
#define FAKEDEC_H

#include <stdint.h>

#define FAKEDEC_MAGIC 0x4345444Bu	/* "KDEC" */

struct fakedec_frame {
	uint32_t magic;
	uint32_t decode_index;	/* pictures decoded before this one */
	uint32_t hash;		/* of the START's bitstream bytes */
	int32_t poc;
	uint32_t width, height;	/* coded, luma pixels */
	uint32_t slices;
	uint32_t frame_num;
};

#endif
