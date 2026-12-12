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
    mtk_hevc_ps_init(&v->hevc);
    mtk_vdec_frames_init(&v->frames);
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

uint32_t mtk_vdec_hevc_refs(const V383_DXVA_PicParams_HEVC *pp)
{
    uint32_t refs = 0;
    unsigned i;

    for (i = 0; i < 15; i++)
        if (pp->RefPicList[i].bPicEntry != 0xFF && pp->RefPicList[i].bPicEntry != 0x7F &&
            V383_PIC_INDEX(pp->RefPicList[i]) < MTK_VDEC_SURFACES)
            refs |= 1u << V383_PIC_INDEX(pp->RefPicList[i]);
    return refs;
}

/* The next NAL unit of s from *pos: after its 00 00 01, up to the next
 * start code, without the zero bytes before it. */
static const uint8_t *next_nal(const uint8_t *s, size_t len, size_t *pos, size_t *nal_len)
{
    size_t i = *pos, start, end;

    for (; i + 3 <= len; i++)
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1)
            break;
    if (i + 3 > len)
        return NULL;
    start = i + 3;
    for (i = start; i + 3 <= len; i++)
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] <= 1)
            break;
    end = i + 3 <= len ? i : len;
    *pos = end;
    while (end > start && !s[end - 1])
        end--;
    *nal_len = end - start;
    return s + start;
}

int mtk_vdec_hevc_au(MtkVdec *v, const V383_DXVA_PicParams_HEVC *pp, const V383_DXVA_Qmatrix_HEVC *qm,
                     unsigned visible_width, unsigned visible_height, const uint8_t *slices, size_t len,
                     uint8_t *buf, size_t cap, MtkVdecAu *au)
{
    MtkHevcPs saved = v->hevc;
    const uint8_t *nal;
    size_t pos = 0, nal_len = 0, n = 0;
    unsigned count = 0;
    long r;
    int k;

    if (V383_PIC_INDEX(pp->CurrPic) >= MTK_VDEC_SURFACES)
        return MTK_VDEC_E_SURFACE;
    k = mtk_hevc_ps_build(&v->hevc, pp, qm, visible_width, visible_height);
    if (k < 0)
        return k;
    if (((k & MTK_HEVC_PS_SEND_VPS) ? v->hevc.vps_len : 0) + ((k & MTK_HEVC_PS_SEND_SPS) ? v->hevc.sps_len : 0) +
            ((k & MTK_HEVC_PS_SEND_PPS) ? v->hevc.pps_len : 0) > cap) {
        v->hevc = saved;
        return MTK_VDEC_E_SPACE;
    }
    if (k & MTK_HEVC_PS_SEND_VPS) {
        memcpy(buf + n, v->hevc.vps, v->hevc.vps_len);
        n += v->hevc.vps_len;
    }
    if (k & MTK_HEVC_PS_SEND_SPS) {
        memcpy(buf + n, v->hevc.sps, v->hevc.sps_len);
        n += v->hevc.sps_len;
    }
    if (k & MTK_HEVC_PS_SEND_PPS) {
        memcpy(buf + n, v->hevc.pps, v->hevc.pps_len);
        n += v->hevc.pps_len;
    }
    while ((nal = next_nal(slices, len, &pos, &nal_len)) != NULL) {
        r = mtk_hevc_slice(pp, nal, nal_len, buf + n, cap - n);
        if (r < 0) {
            /* Not sent: the next picture must send these sets again. */
            v->hevc = saved;
            return r == MTK_HEVC_E_SPACE ? MTK_VDEC_E_SPACE : (int)r;
        }
        n += (size_t)r;
        count++;
    }
    if (!count) {
        v->hevc = saved;
        return MTK_VDEC_E_SLICE;
    }
    if (k)
        v->sets_sent++;
    au->surface = V383_PIC_INDEX(pp->CurrPic);
    au->refs = mtk_vdec_hevc_refs(pp);
    au->len = n;
    au->sets = k;
    return 0;
}

uint32_t mtk_vdec_vp9_refs(const V383_DXVA_PicParams_VP9 *pp)
{
    uint32_t refs = 0;
    unsigned i;

    for (i = 0; i < 8; i++)
        if (pp->ref_frame_map[i].bPicEntry != 0xFF && pp->ref_frame_map[i].bPicEntry != 0x7F &&
            V383_PIC_INDEX(pp->ref_frame_map[i]) < MTK_VDEC_SURFACES)
            refs |= 1u << V383_PIC_INDEX(pp->ref_frame_map[i]);
    return refs;
}

int mtk_vdec_vp9_au(const V383_DXVA_PicParams_VP9 *pp, const uint8_t *frame, size_t len, uint8_t *buf,
                    size_t cap, MtkVdecAu *au)
{
    int r;

    if (V383_PIC_INDEX(pp->CurrPic) >= MTK_VDEC_SURFACES)
        return MTK_VDEC_E_SURFACE;
    r = mtk_vp9_frame_check(pp, frame, len);
    if (r)
        return r;
    if (len > cap)
        return MTK_VDEC_E_SPACE;
    memcpy(buf, frame, len);
    au->surface = V383_PIC_INDEX(pp->CurrPic);
    au->refs = mtk_vdec_vp9_refs(pp);
    au->len = len;
    au->sets = 0;
    return 0;
}
