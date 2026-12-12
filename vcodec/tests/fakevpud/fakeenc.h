/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the made-up encoder (fakeenc.c) puts in each frame's bitstream, in
 * a user data SEI message with FAKEENC_UUID, for the AP side to check
 * (vcuhost --encode): the frame it read, the FNV-1a hash of the visible
 * picture as it read it from the input planes (luma rows, then the
 * interleaved chroma rows), and the configuration in force for it. All
 * fields little-endian, in this order.
 */
#ifndef FAKEENC_H
#define FAKEENC_H

#include <stdint.h>

#define FAKEENC_MAGIC 0x434E454Bu	/* "KENC" */
#define FAKEENC_UUID                                                                                    \
	{ 0x6b, 0x65, 0x6e, 0x63, 0x2d, 0x6d, 0x74, 0x36, 0x37, 0x38, 0x39, 0x2d, 0x66, 0x61, 0x6b, 0x65 }

struct fakeenc_info {
	uint32_t magic;
	uint32_t frame;		/* frames encoded before this one */
	uint32_t hash;
	uint32_t key;
	uint32_t timestamp_lo, timestamp_hi;	/* the VSI's for this frame */
	uint32_t width, height;	/* config.pic_w, pic_h */
	uint32_t buf_w, buf_h;	/* the input's luma stride and rows */
	uint32_t planes;	/* the input's planes */
	uint32_t input_fourcc;
	uint32_t profile, level;	/* config's */
	uint32_t bitrate, bitratemode, framerate;
	uint32_t gop_size, intra_period;
	uint32_t i_qp, p_qp, max_qp, min_qp;
	uint32_t prependheader;
	uint32_t forced;	/* VENC_SET_PARAM_FORCE_INTRA taken so far */
	uint32_t changes;	/* other parameter changes taken so far */
};

#define FAKEENC_INFO_WORDS (sizeof(struct fakeenc_info) / 4)

#endif
