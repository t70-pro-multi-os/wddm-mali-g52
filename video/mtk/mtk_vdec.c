// SPDX-License-Identifier: GPL-2.0
/*
 * mtk_vdec.c - what the MT6789 backend sends the stock decoder for each
 * DXVA picture; see mtk_vdec.h.
 */
#include <string.h>

#include "mtk_vdec.h"

void mtk_vdec_init(MtkVdec *v)
{
    memset(v, 0, sizeof(*v));
    mtk_h264_ps_init(&v->ps);
}

uint32_t mtk_vdec_h264_refs(const V383_DXVA_PicParams_H264 *pp)
{
    uint32_t refs = 0;
    unsigned i;

    for (i = 0; i < 16; i++)
        if (!V383_PIC_UNUSED(pp->RefFrameList[i]) && !((pp->NonExistingFrameFlags >> i) & 1) &&
            V383_PIC_INDEX(pp->RefFrameList[i]) < MTK_VDEC_SURFACES)
            refs |= 1u << V383_PIC_INDEX(pp->RefFrameList[i]);
    return refs;
}

/* The first NAL unit of the slices: after its 00 00 01. */
static const uint8_t *first_nal(const uint8_t *s, size_t len, size_t *nal_len)
{
    size_t i;

    for (i = 0; i + 3 <= len; i++)
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1) {
            *nal_len = len - i - 3;
            return s + i + 3;
        }
    return NULL;
}

int mtk_vdec_h264_au(MtkVdec *v, const V383_DXVA_PicParams_H264 *pp, const V383_DXVA_Qmatrix_H264 *qm,
                     unsigned visible_width, unsigned visible_height, const uint8_t *slices, size_t len,
                     uint8_t *buf, size_t cap, MtkVdecAu *au)
{
    MtkH264Ps saved = v->ps;
    const uint8_t *nal;
    size_t nal_len = 0, n = 0;
    unsigned pps_id = 0;
    int k;

    if (V383_PIC_INDEX(pp->CurrPic) >= MTK_VDEC_SURFACES)
        return MTK_VDEC_E_SURFACE;
    nal = first_nal(slices, len, &nal_len);
    if (!nal || mtk_h264_slice_pps_id(nal, nal_len, &pps_id))
        return MTK_VDEC_E_SLICE;
    k = mtk_h264_ps_build(&v->ps, pp, qm, pps_id, visible_width, visible_height);
    if (k < 0)
        return k;
    if (((k & MTK_H264_PS_SEND_SPS) ? v->ps.sps_len : 0) + ((k & MTK_H264_PS_SEND_PPS) ? v->ps.pps_len : 0) +
            len > cap) {
        /* Not sent: the next picture must send these sets again. */
        v->ps = saved;
        return MTK_VDEC_E_SPACE;
    }
    if (k & MTK_H264_PS_SEND_SPS) {
        memcpy(buf, v->ps.sps, v->ps.sps_len);
        n = v->ps.sps_len;
    }
    if (k & MTK_H264_PS_SEND_PPS) {
        memcpy(buf + n, v->ps.pps, v->ps.pps_len);
        n += v->ps.pps_len;
    }
    memcpy(buf + n, slices, len);
    if (k)
        v->sets_sent++;
    au->surface = V383_PIC_INDEX(pp->CurrPic);
    au->refs = mtk_vdec_h264_refs(pp);
    au->len = n + len;
    au->sets = k;
    return 0;
}

int mtk_vdec_busy(const MtkVdec *v, uint32_t s)
{
    return s >= MTK_VDEC_SURFACES || ((v->held >> s) & 1);
}

void mtk_vdec_sent(MtkVdec *v, uint32_t s)
{
    if (s < MTK_VDEC_SURFACES)
        v->held |= 1u << s;
}

int mtk_vdec_back(MtkVdec *v, uint32_t s)
{
    if (s >= MTK_VDEC_SURFACES || !((v->held >> s) & 1))
        return -1;
    v->held &= ~(1u << s);
    return 0;
}
