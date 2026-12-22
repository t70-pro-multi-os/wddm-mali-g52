/* SPDX-License-Identifier: GPL-2.0 */
/*
 * LK's devinfo for the stock codec files (docs/MT6789-VIDEO.md section 6,
 * "The eFuse words"): the bytes of the boot device tree's /chosen
 * atag,devinfo, a little-endian word count and then that many words. The
 * firmware republishes them as \_SB.DVIF and VCU0's DVIN method returns
 * them, or an empty buffer when there are none; mtkvcu evaluates DVIN,
 * keeps the bytes and gives them to the service (IOCTL_MTKVCU_DEVINFO),
 * and vcuhost serves them as /proc/device-tree/chosen/atag,devinfo.
 *
 * No operating system in here: mtkvcu.sys, vcuhost and tests/mtkvcu-host
 * use the same checks.
 */
#ifndef VCU_DEVINFO_H
#define VCU_DEVINFO_H

#ifdef _KERNEL_MODE
#ifndef VCU_KERNEL_STDINT
#define VCU_KERNEL_STDINT
typedef signed __int8 int8_t;
typedef unsigned __int8 uint8_t;
typedef unsigned __int16 uint16_t;
typedef __int32 int32_t;
typedef unsigned __int32 uint32_t;
typedef __int64 int64_t;
typedef unsigned __int64 uint64_t;
#endif
#else
#include <stdint.h>
#endif

/* The stock nvmem provider (mtk-devinfo.c) takes at most 400 words; LK
 * writes 220 (884 bytes). */
#define VCU_DEVINFO_MAX_WORDS 400u
#define VCU_DEVINFO_MAX_BYTES (4u + 4u * VCU_DEVINFO_MAX_WORDS)
/* The word the stock decoder and encoder read (eFuse 0x11C10040). */
#define VCU_DEVINFO_CODEC_WORD 3u

/* What DVIN gave, as mtkvcu records it (VCU_DEVINFO's V[0]). */
#define VCU_DEVINFO_NONE 0u	/* no DVIN, or an empty buffer: no file */
#define VCU_DEVINFO_SERVED 1u	/* LK's devinfo: the file */
#define VCU_DEVINFO_BAD 2u	/* DVIN failed, or not LK's devinfo: no file */

static inline uint32_t vcu_devinfo_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The codec's word out of the bytes mtkvcu keeps: 0 when they end before. */
static inline int vcu_devinfo_codec(const uint8_t *kept, uint32_t len, uint32_t *word)
{
	*word = 0;
	if (len < 4u + 4u * (VCU_DEVINFO_CODEC_WORD + 1u))
		return 0;
	*word = vcu_devinfo_le32(kept + 4u + 4u * VCU_DEVINFO_CODEC_WORD);
	return 1;
}

/* What the stock decoder takes from that word (libvcodecdrv_v3a.so,
 * QueryCapability at 0x50c54): bits 7:6 the largest picture, bit 8 HEVC
 * off, bit 10 VP9 off. Its own answer for HEVC is 4096x2176 whatever bits
 * 7:6 say, but the stock system offers HEVC at the size of the others
 * (media_codecs_c2.xml:142, 175, 228). */
#define VCU_DEVINFO_NO_HEVC (1u << 8)
#define VCU_DEVINFO_NO_VP9 (1u << 10)
static inline void vcu_devinfo_picture(uint32_t word, uint32_t *width, uint32_t *height)
{
	const uint32_t size = word >> 6 & 3u;

	*width = size == 2 ? 1920 : size == 3 ? 2048 : 2560;
	*height = size >= 2 ? 1088 : 1440;
}

/* The bytes of LK's devinfo at the start of buf: 0 when len is 0 (none),
 * 4 + 4 * count when the count is at most VCU_DEVINFO_MAX_WORDS and its
 * words are all in buf, else -1 (not LK's devinfo). Bytes past the count's
 * words are not part of it, as the stock provider reads them. */
static inline int32_t vcu_devinfo_size(const uint8_t *buf, uint32_t len)
{
	uint32_t count;

	if (len == 0)
		return 0;
	if (!buf || len < 4)
		return -1;
	count = vcu_devinfo_le32(buf);
	if (count > VCU_DEVINFO_MAX_WORDS || count > (len - 4) / 4)
		return -1;
	return (int32_t)(4 + 4 * count);
}

/* IOCTL_ACPI_EVAL_METHOD's answer (acpiioct.h, ACPI_EVAL_OUTPUT_BUFFER_V1),
 * by offset so the host tests read it the same way. */
#define VCU_ACPI_OUT_SIGNATURE 0x426F6541u	/* 'BoeA' */
#define VCU_ACPI_OUT_LENGTH 4u
#define VCU_ACPI_OUT_COUNT 8u
#define VCU_ACPI_OUT_ARG_TYPE 12u
#define VCU_ACPI_OUT_ARG_LENGTH 14u
#define VCU_ACPI_OUT_ARG_DATA 16u
#define VCU_ACPI_ARG_BUFFER 2u

/* The first argument of an answer of n bytes when it is a buffer: 0 and
 * *data, *len, or -1 when the answer is malformed or not a buffer. */
static inline int vcu_acpi_buffer(const uint8_t *out, uint32_t n, const uint8_t **data, uint32_t *len)
{
	uint32_t length, dlen;

	*data = 0;
	*len = 0;
	if (!out || n < VCU_ACPI_OUT_ARG_DATA || vcu_devinfo_le32(out) != VCU_ACPI_OUT_SIGNATURE)
		return -1;
	length = vcu_devinfo_le32(out + VCU_ACPI_OUT_LENGTH);
    if (length < VCU_ACPI_OUT_ARG_DATA || length > n || vcu_devinfo_le32(out + VCU_ACPI_OUT_COUNT) != 1)
		return -1;
	if ((uint32_t)(out[VCU_ACPI_OUT_ARG_TYPE] | out[VCU_ACPI_OUT_ARG_TYPE + 1] << 8) != VCU_ACPI_ARG_BUFFER)
		return -1;
	dlen = (uint32_t)(out[VCU_ACPI_OUT_ARG_LENGTH] | out[VCU_ACPI_OUT_ARG_LENGTH + 1] << 8);
	if (VCU_ACPI_OUT_ARG_DATA + dlen > length)
		return -1;
	*data = out + VCU_ACPI_OUT_ARG_DATA;
	*len = dlen;
	return 0;
}

/* DVIN's answer (n bytes of IOCTL_ACPI_EVAL_METHOD's output) as mtkvcu
 * keeps it: LK's devinfo into kept (VCU_DEVINFO_MAX_BYTES), *kept_len its
 * length, 0 when there is none or the answer is not LK's devinfo. Returns
 * which it was (VCU_DEVINFO_*). */
static inline uint32_t vcu_devinfo_take(const uint8_t *out, uint32_t n, uint8_t *kept, uint32_t *kept_len)
{
	const uint8_t *data;
	uint32_t len, i;
	int32_t size;

	*kept_len = 0;
	if (vcu_acpi_buffer(out, n, &data, &len))
		return VCU_DEVINFO_BAD;
	size = vcu_devinfo_size(data, len);
	if (size < 0)
		return VCU_DEVINFO_BAD;
	for (i = 0; i < (uint32_t)size; i++)
		kept[i] = data[i];
	*kept_len = (uint32_t)size;
	return size ? VCU_DEVINFO_SERVED : VCU_DEVINFO_NONE;
}

/* IOCTL_MTKVCU_DEVINFO's answer (vcodec/include/mtkvcu_ioctl.h) from what
 * mtkvcu kept: the len bytes into the caller's out_len-byte buffer.
 * Returns the request's information, 0 when there is none (no file), or
 * -1 when the buffer cannot hold them (STATUS_BUFFER_TOO_SMALL, nothing
 * copied). */
static inline int32_t vcu_devinfo_answer(const uint8_t *kept, uint32_t len, uint8_t *out, uint64_t out_len)
{
	uint32_t i;

	if (!len)
		return 0;
	if (!out || out_len < len)
		return -1;
	for (i = 0; i < len; i++)
		out[i] = kept[i];
	return (int32_t)len;
}

#endif
