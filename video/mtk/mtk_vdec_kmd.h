/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mtk_vdec_kmd.h - the MT6789 decoder's calls from the UMD
 * (docs/MT6789-VIDEO.md, "Decode requests"). The UMD's backend sends each
 * as MW_ESCAPE_VDEC_CALL, the escape and VDEC_KMD_CALL of the VDPU383
 * path (video/vdec_kmd.h), on a D3D device of its own. maliwddm makes it in
 * a decode session of mtkvcu that it opens from kernel mode for that
 * device (drivers/maliwddm/vdecproxy.c): the interface
 * MTK_VDEC_INTERFACE_GUID with the reference string "vdec", which mtkvcu
 * opens to kernel callers only. mtkvcu turns the calls into the decoder's
 * messages (drivers/mtkvcu/vdec_core.c).
 *
 * Until SPM0 has the codec lease (section 7) mtkvcu cannot power VDEC, so
 * IOCTL_MTK_VDEC_OPEN fails with STATUS_DEVICE_NOT_READY and the record
 * says so (VCU_DECODE); the UMD then offers no MT6789 decoding. The calls
 * that give the decoder its buffers and pictures come with the lease, as
 * they map the application's textures into the codec's IOMMU ports.
 *
 * Shared by the UMD, maliwddm, mtkvcu and the host tests; plain C, no C
 * library, kernel-safe. The escape's check needs video/vdec_kmd.h
 * included first; mtkvcu, which gets the calls themselves, does not.
 */
#ifndef MTK_VDEC_KMD_H
#define MTK_VDEC_KMD_H

/* mtkvcu's decode sessions: the device interface and its reference. */
#define MTK_VDEC_INTERFACE_GUID_INIT \
    {0xa04a7986, 0xdc2f, 0x4bcc, {0x9b, 0x7e, 0x1b, 0xf3, 0x46, 0x37, 0xb1, 0x3d}}
#define MTK_VDEC_REFERENCE L"vdec"

/* FILE_DEVICE_UNKNOWN, METHOD_BUFFERED, FILE_ANY_ACCESS; next to mtkvcu's
 * own calls for the codec service (vcodec/include/mtkvcu_ioctl.h). */
#define MTK_VDEC_KMD_CTL(fn) ((0x22u << 16) | ((unsigned)(fn) << 2))

/* A decoder for this session (one at a time): in MTK_VDEC_OPEN_IN, out
 * nothing. */
#define IOCTL_MTK_VDEC_OPEN MTK_VDEC_KMD_CTL(0x910)

typedef struct MTK_VDEC_OPEN_IN {
    unsigned int Codec;         /* enum mtk_codec_type (vcodec/include/vcu_uapi.h) */
    unsigned int Planes;        /* each frame buffer's planes: 2 (NV12, P010) */
    unsigned int Width;         /* the coded size, luma pixels */
    unsigned int Height;
    unsigned int reserved[4];   /* 0 */
} MTK_VDEC_OPEN_IN;

#ifdef VDEC_KMD_H
typedef char mtk_vdec_kmd_fits[sizeof(MTK_VDEC_OPEN_IN) <= VDEC_KMD_DATA ? 1 : -1];

/* The calls a session may make, and their sizes. */
V383_INLINE int mtk_vdec_kmd_sizes(unsigned ioctl, unsigned *in_size, unsigned *out_size)
{
    switch (ioctl) {
    case IOCTL_MTK_VDEC_OPEN:
        *in_size = sizeof(MTK_VDEC_OPEN_IN);
        *out_size = 0;
        return 1;
    default:
        return 0;
    }
}

/* The KMD's check of one escape on its own copy, as vdec_kmd_check for
 * the VDPU383: VDEC_KMD_OK or VDEC_KMD_E_*. */
V383_INLINE int mtk_vdec_kmd_check(const VDEC_KMD_CALL *c, unsigned size, int have_device)
{
    unsigned in_size, out_size;

    if (size < sizeof(*c) || c->Code != MW_ESCAPE_VDEC_CALL)
        return VDEC_KMD_E_SIZE;
    if (c->Version != VDEC_KMD_VERSION)
        return VDEC_KMD_E_VERSION;
    if (c->Ioctl == VDEC_KMD_PROBE)
        return VDEC_KMD_OK;
    if (!mtk_vdec_kmd_sizes(c->Ioctl, &in_size, &out_size))
        return VDEC_KMD_E_CALL;
    if (c->InSize != in_size || c->OutSize != out_size)
        return VDEC_KMD_E_LENGTH;
    if (!have_device)
        return VDEC_KMD_E_DEVICE;
    return VDEC_KMD_OK;
}
#endif /* VDEC_KMD_H */

#endif /* MTK_VDEC_KMD_H */
