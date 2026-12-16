/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VENC_KMD_H
#define MTK_VENC_KMD_H

/* Kernel-only encoder sessions. OPEN negotiates INIT and the service's
 * VSI; the file's lifetime bounds the session and its power references. */
#define MTK_VENC_INTERFACE_GUID_INIT \
	{0x6ba2d61f, 0xf8e0, 0x4d56, {0xa4, 0x6a, 0x37, 0x6b, 0x47, 0xfe, 0x8f, 0x80}}
#define MTK_VENC_REFERENCE L"venc"
#define IOCTL_MTK_VENC_OPEN ((0x22u << 16) | (0x920u << 2))

typedef struct MTK_VENC_OPEN_IN {
	unsigned int Codec;       /* VENC_H264 or VENC_H265 */
	unsigned int Reserved;    /* zero */
} MTK_VENC_OPEN_IN;

#endif
