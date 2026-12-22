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
 * OPEN negotiates a decoder instance and its VSI with the stock service.
 * It requires an active parent lease, the multimedia IOMMU and the daemon's
 * hello. SUBMIT stages an access unit and optionally a frame, STATUS
 * reports the stream layout and completed pictures, COPY consumes the
 * oldest display entry, and RESET flushes or drains the stream.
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
#define IOCTL_MTK_VDEC_OPEN   MTK_VDEC_KMD_CTL(0x910)
#define IOCTL_MTK_VDEC_SUBMIT MTK_VDEC_KMD_CTL(0x911)
#define IOCTL_MTK_VDEC_STATUS MTK_VDEC_KMD_CTL(0x912)
#define IOCTL_MTK_VDEC_COPY   MTK_VDEC_KMD_CTL(0x913)
#define IOCTL_MTK_VDEC_RESET  MTK_VDEC_KMD_CTL(0x914)
#define IOCTL_MTK_VDEC_QUERY  MTK_VDEC_KMD_CTL(0x915)

#define MTK_VDEC_ABI_VERSION 2u
#define MTK_VDEC_CAP_H264 (1u << 0)
#define MTK_VDEC_CAP_HEVC (1u << 1)
#define MTK_VDEC_CAP_VP9  (1u << 2)

#define MTK_VDEC_CODEC_H264 1u
#define MTK_VDEC_CODEC_HEVC 2u
#define MTK_VDEC_CODEC_VP9  5u

#define MTK_VDEC_RES_CHANGE            (1u << 0)
#define MTK_VDEC_HW_NOT_SUPPORT        (1u << 2)
#define MTK_VDEC_NEED_SEQ_HEADER       (1u << 3)
#define MTK_VDEC_NEED_MORE_OUTPUT_BUF  (1u << 4)
#define MTK_VDEC_OUTPUT_NOT_GENERATED  (1u << 6)

#define MTK_VDEC_NO_FRAME 0xffffffffu
#define MTK_VDEC_FLUSH   0u
#define MTK_VDEC_DRAIN   1u

typedef struct MTK_VDEC_QUERY_OUT {
    unsigned int Version;
    unsigned int Codecs;
    unsigned int MaxWidth[3];          /* by the codec's bit in Codecs: */
    unsigned int MaxHeight[3];         /* mtk_vdec_fits */
} MTK_VDEC_QUERY_OUT;

typedef struct MTK_VDEC_OPEN_IN {
    unsigned int Codec;         /* enum mtk_codec_type (vcodec/include/vcu_uapi.h) */
    unsigned int Planes;        /* each frame buffer's planes: 2 */
    unsigned int Width;         /* maximum visible size, luma pixels */
    unsigned int Height;
    unsigned int reserved[4];   /* 0 */
} MTK_VDEC_OPEN_IN;

typedef struct MTK_VDEC_LAYOUT {
    unsigned int Width, Height;        /* coded picture size */
    unsigned int BufferWidth, BufferHeight;
    unsigned int PlaneBytes[2];
    unsigned int CropLeft, CropTop, CropWidth, CropHeight;
    unsigned int Fourcc, BitDepth, LayoutMode, Dpb;
} MTK_VDEC_LAYOUT;

typedef struct MTK_VDEC_SUBMIT_IN {
    unsigned long long Data;           /* caller VA, or zero to replay */
    unsigned int Bytes;                /* zero when ReplayInput is set */
    unsigned int Frame;                /* 0..63, or NO_FRAME for headers */
    unsigned int Reserved[2];          /* 0 */
} MTK_VDEC_SUBMIT_IN;

typedef struct MTK_VDEC_STATUS_OUT {
    unsigned long long Held;           /* frame indices still in the DPB */
    unsigned int NextFrame;            /* oldest display entry, or NO_FRAME */
    unsigned int Changed;              /* stock VDEC_* sequence/status flags */
    unsigned int ReplayInput;          /* submit this input again with a frame */
    unsigned int Reserved;
    MTK_VDEC_LAYOUT Layout;            /* sequence layout, zero before header */
    MTK_VDEC_LAYOUT NextLayout;        /* NextFrame layout, zero without an entry */
} MTK_VDEC_STATUS_OUT;

typedef struct MTK_VDEC_COPY_IN {
    unsigned long long Plane[2];       /* caller VAs written during this call */
    unsigned int Capacity[2];
    unsigned int Frame;               /* NextFrame from STATUS */
    unsigned int Reserved;            /* 0 */
} MTK_VDEC_COPY_IN;

typedef struct MTK_VDEC_COPY_OUT {
    unsigned long long Timestamp;     /* stock decode timestamp */
    MTK_VDEC_LAYOUT Layout;           /* layout on submission, raw pixels */
    unsigned int Flags;              /* stock VDEC_FB_* flags */
    unsigned int Field;
} MTK_VDEC_COPY_OUT;

typedef struct MTK_VDEC_RESET_IN {
    unsigned int Mode;                /* MTK_VDEC_FLUSH or MTK_VDEC_DRAIN */
    unsigned int Reserved;            /* 0 */
} MTK_VDEC_RESET_IN;

typedef char mtk_vdec_kmd_layout[
    sizeof(MTK_VDEC_OPEN_IN) == 32 && sizeof(MTK_VDEC_SUBMIT_IN) == 24 &&
    sizeof(MTK_VDEC_QUERY_OUT) == 32 && sizeof(MTK_VDEC_STATUS_OUT) == 136 && sizeof(MTK_VDEC_COPY_IN) == 32 &&
    sizeof(MTK_VDEC_COPY_OUT) == 72 && sizeof(MTK_VDEC_RESET_IN) == 8 ? 1 : -1];

/* A picture within a codec's limits, either way up: the stock decoder
 * takes 1440x2560 where it takes 2560x1440, and the stock system offers
 * both (media_codecs_c2.xml, can-swap-width-height). */
static inline int mtk_vdec_fits(const MTK_VDEC_QUERY_OUT *caps, unsigned bit, unsigned width, unsigned height)
{
    return (width <= caps->MaxWidth[bit] && height <= caps->MaxHeight[bit]) ||
           (width <= caps->MaxHeight[bit] && height <= caps->MaxWidth[bit]);
}

/* The calls a session may make, and their sizes. */
static inline int mtk_vdec_kmd_sizes(unsigned ioctl, unsigned *in_size, unsigned *out_size)
{
    switch (ioctl) {
    case IOCTL_MTK_VDEC_QUERY:
        *in_size = 0;
        *out_size = sizeof(MTK_VDEC_QUERY_OUT);
        return 1;
    case IOCTL_MTK_VDEC_OPEN:
        *in_size = sizeof(MTK_VDEC_OPEN_IN);
        *out_size = 0;
        return 1;
    case IOCTL_MTK_VDEC_SUBMIT:
        *in_size = sizeof(MTK_VDEC_SUBMIT_IN);
        *out_size = sizeof(MTK_VDEC_STATUS_OUT);
        return 1;
    case IOCTL_MTK_VDEC_STATUS:
        *in_size = 0;
        *out_size = sizeof(MTK_VDEC_STATUS_OUT);
        return 1;
    case IOCTL_MTK_VDEC_COPY:
        *in_size = sizeof(MTK_VDEC_COPY_IN);
        *out_size = sizeof(MTK_VDEC_COPY_OUT);
        return 1;
    case IOCTL_MTK_VDEC_RESET:
        *in_size = sizeof(MTK_VDEC_RESET_IN);
        *out_size = sizeof(MTK_VDEC_STATUS_OUT);
        return 1;
    default:
        return 0;
    }
}

#ifdef VDEC_KMD_H
typedef char mtk_vdec_kmd_fits[
    sizeof(MTK_VDEC_STATUS_OUT) <= VDEC_KMD_DATA && sizeof(MTK_VDEC_COPY_OUT) <= VDEC_KMD_DATA ? 1 : -1];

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
