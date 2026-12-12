// SPDX-License-Identifier: GPL-2.0
/*
 * h264_ps.c - H.264 SPS and PPS from DXVA_PicParams_H264 and
 * DXVA_Qmatrix_H264 (h264_ps.h). Written from ITU-T H.264 (08/2021)
 * clauses 7.3.2.1, 7.3.2.2, E.1.1 and table A-1.
 */
#include <string.h>

#include "h264_ps.h"

/* ---- bit writer: RBSP, then escaped into a NAL unit */

#define RBSP_BYTES (MTK_H264_PS_BYTES / 2)

typedef struct Bits {
    uint8_t buf[RBSP_BYTES];
    size_t bit;
    int overflow;
} Bits;

static void put(Bits *b, unsigned n, uint32_t v)
{
    while (n--) {
        size_t byte = b->bit >> 3;

        if (byte >= sizeof(b->buf)) {
            b->overflow = 1;
            return;
        }
        if (!(b->bit & 7))
            b->buf[byte] = 0;
        if ((v >> n) & 1)
            b->buf[byte] |= (uint8_t)(0x80u >> (b->bit & 7));
        b->bit++;
    }
}

static void ue(Bits *b, uint32_t v)
{
    uint64_t x = (uint64_t)v + 1;
    unsigned len = 0;

    while ((x >> len) > 1)
        len++;
    put(b, len, 0);
    put(b, len + 1 > 32 ? 32 : len + 1, (uint32_t)x);
}

static void se(Bits *b, int32_t v)
{
    ue(b, v > 0 ? 2u * (uint32_t)v - 1 : 2u * (uint32_t)-v);
}

static void trailing(Bits *b)
{
    put(b, 1, 1);
    while (b->bit & 7)
        put(b, 1, 0);
}

/* 00 00 00 01, the NAL header, the RBSP with emulation prevention. */
static size_t nal(uint8_t *out, unsigned header, const Bits *b)
{
    size_t i, n = 0, zeros = 0, len = b->bit >> 3;

    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 1;
    out[n++] = (uint8_t)header;
    for (i = 0; i < len; i++) {
        if (zeros >= 2 && b->buf[i] <= 3) {
            out[n++] = 3;
            zeros = 0;
        }
        out[n++] = b->buf[i];
        zeros = b->buf[i] ? 0 : zeros + 1;
    }
    return n;
}

/* ---- levels (table A-1): MaxFS and MaxDpbMbs */

static const struct {
    uint8_t idc;
    uint32_t max_fs, max_dpb_mbs;
} levels[] = {
    { 10, 99, 396 },        { 11, 396, 900 },       { 12, 396, 2376 },      { 13, 396, 2376 },
    { 20, 396, 2376 },      { 21, 792, 4752 },      { 22, 1620, 8100 },     { 30, 1620, 8100 },
    { 31, 3600, 18000 },    { 32, 5120, 20480 },    { 40, 8192, 32768 },    { 41, 8192, 32768 },
    { 42, 8704, 34816 },    { 50, 22080, 110400 },  { 51, 36864, 184320 },  { 52, 36864, 184320 },
    { 60, 139264, 696320 }, { 61, 139264, 696320 }, { 62, 139264, 696320 },
};

static unsigned level_for(uint32_t frame_mbs, unsigned refs, unsigned bipred_8x8)
{
    unsigned i, n = sizeof(levels) / sizeof(levels[0]);
    uint64_t dpb = (uint64_t)frame_mbs * (refs ? refs : 1);

    for (i = 0; i < n; i++)
        if (levels[i].max_fs >= frame_mbs && levels[i].max_dpb_mbs >= dpb)
            break;
    if (i == n)
        i = n - 1;
    /* MinLumaBiPredSize is 8x8 from level 3.1 up (table A-1): a stream
     * that says so gets at least 3.1. */
    if (bipred_8x8 && levels[i].idc < 31)
        return 31;
    return levels[i].idc;
}

static int flat(const uint8_t *l, unsigned n)
{
    while (n--)
        if (l[n] != 16)
            return 0;
    return 1;
}

/* A scaling list in zig-zag order, delta coded (7.3.2.1.1.1). */
static void scaling_list(Bits *b, const uint8_t *zz, unsigned n)
{
    int last = 8;
    unsigned j;

    for (j = 0; j < n; j++) {
        int delta = ((zz[j] - last + 128) & 255) - 128;

        se(b, delta);
        last = zz[j];
    }
}

void mtk_h264_ps_init(MtkH264Ps *st)
{
    memset(st, 0, sizeof(*st));
}

int mtk_h264_ps_build(MtkH264Ps *st, const V383_DXVA_PicParams_H264 *pp, const V383_DXVA_Qmatrix_H264 *qm,
                      unsigned pps_id, unsigned visible_width, unsigned visible_height)
{
    Bits b;
    uint8_t sps[MTK_H264_PS_BYTES], pps[MTK_H264_PS_BYTES];
    unsigned chroma = V383_PP_GET(pp, V383_PP_CHROMA_FORMAT_IDC, 2);
    unsigned frame_mbs_only = V383_PP_GET(pp, V383_PP_FRAME_MBS_ONLY, 1);
    unsigned field = V383_PP_GET(pp, V383_PP_FIELD_PIC_FLAG, 1);
    unsigned t8x8 = V383_PP_GET(pp, V383_PP_TRANSFORM_8X8, 1);
    unsigned w = pp->wFrameWidthInMbsMinus1 + 1u, h = pp->wFrameHeightInMbsMinus1 + 1u;
    unsigned mbaff = st->mbaff, profile, i, j, lists, crop_x, crop_y, unit_x, unit_y;
    size_t sps_len, pps_len;
    int scaling, r = 0;

    if (pp->pic_order_cnt_type == 1)
        return MTK_H264_E_POC1;
    if (pp->num_slice_groups_minus1)
        return MTK_H264_E_FMO;
    if (pps_id > 255 || pp->pic_order_cnt_type > 2 || pp->log2_max_frame_num_minus4 > 12 ||
        pp->log2_max_pic_order_cnt_lsb_minus4 > 12 || pp->bit_depth_luma_minus8 > 6 ||
        pp->bit_depth_chroma_minus8 > 6 || pp->num_ref_frames > 16 || pp->num_ref_idx_l0_active_minus1 > 31 ||
        pp->num_ref_idx_l1_active_minus1 > 31 || (!frame_mbs_only && (h & 1)))
        return MTK_H264_E_PARAM;
    scaling = 0;
    if (qm) {
        /* A scaling list entry is 1 to 255; the 8x8 lists count only with
         * the 8x8 transform. */
        for (i = 0; i < 6; i++)
            for (j = 0; j < 16; j++)
                if (!qm->bScalingLists4x4[i][j])
                    return MTK_H264_E_PARAM;
        for (i = 0; t8x8 && i < 2; i++)
            for (j = 0; j < 64; j++)
                if (!qm->bScalingLists8x8[i][j])
                    return MTK_H264_E_PARAM;
        scaling = !flat(&qm->bScalingLists4x4[0][0], 6 * 16) ||
                  (t8x8 && !flat(&qm->bScalingLists8x8[0][0], 2 * 64));
    }
    /* A frame picture says what MBAFF is; a field picture keeps it. */
    if (!frame_mbs_only && !field)
        mbaff = V383_PP_GET(pp, V383_PP_MBAFF_FRAME_FLAG, 1);

    if (chroma == 3)
        profile = 244;
    else if (chroma == 2)
        profile = 122;
    else if (pp->bit_depth_luma_minus8 || pp->bit_depth_chroma_minus8)
        profile = 110;
    else
        profile = 100;

    /* ---- SPS (7.3.2.1.1) */
    memset(&b, 0, sizeof(b));
    put(&b, 8, profile);
    put(&b, 8, 0);                                      /* constraint_set0..5, reserved */
    put(&b, 8, level_for(w * h, pp->num_ref_frames, V383_PP_GET(pp, V383_PP_MIN_LUMA_BIPRED_8X8, 1)));
    ue(&b, 0);                                          /* seq_parameter_set_id */
    ue(&b, chroma);
    if (chroma == 3)
        put(&b, 1, 0);                                  /* separate_colour_plane_flag */
    ue(&b, pp->bit_depth_luma_minus8);
    ue(&b, pp->bit_depth_chroma_minus8);
    put(&b, 1, 0);                                      /* qpprime_y_zero_transform_bypass_flag */
    put(&b, 1, 0);                                      /* seq_scaling_matrix_present_flag */
    ue(&b, pp->log2_max_frame_num_minus4);
    ue(&b, pp->pic_order_cnt_type);
    if (pp->pic_order_cnt_type == 0)
        ue(&b, pp->log2_max_pic_order_cnt_lsb_minus4);
    ue(&b, pp->num_ref_frames);
    put(&b, 1, 1);                                      /* gaps_in_frame_num_value_allowed_flag */
    ue(&b, w - 1);
    ue(&b, (frame_mbs_only ? h : h / 2) - 1);           /* pic_height_in_map_units_minus1 */
    put(&b, 1, frame_mbs_only);
    if (!frame_mbs_only)
        put(&b, 1, mbaff);
    put(&b, 1, pp->direct_8x8_inference_flag);
    unit_x = chroma == 1 || chroma == 2 ? 2 : 1;
    unit_y = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
    crop_x = visible_width && visible_width <= 16 * w ? (16 * w - visible_width) / unit_x : 0;
    crop_y = visible_height && visible_height <= 16 * h ? (16 * h - visible_height) / unit_y : 0;
    put(&b, 1, crop_x || crop_y);                       /* frame_cropping_flag */
    if (crop_x || crop_y) {
        ue(&b, 0);
        ue(&b, crop_x);
        ue(&b, 0);
        ue(&b, crop_y);
    }
    put(&b, 1, 1);                                      /* vui_parameters_present_flag */
    put(&b, 1, 0);                                      /* aspect_ratio_info_present_flag */
    put(&b, 1, 0);                                      /* overscan_info_present_flag */
    put(&b, 1, 0);                                      /* video_signal_type_present_flag */
    put(&b, 1, 0);                                      /* chroma_loc_info_present_flag */
    put(&b, 1, 0);                                      /* timing_info_present_flag */
    put(&b, 1, 0);                                      /* nal_hrd_parameters_present_flag */
    put(&b, 1, 0);                                      /* vcl_hrd_parameters_present_flag */
    put(&b, 1, 0);                                      /* pic_struct_present_flag */
    put(&b, 1, 1);                                      /* bitstream_restriction_flag */
    put(&b, 1, 1);                                      /* motion_vectors_over_pic_boundaries_flag */
    ue(&b, 2);                                          /* max_bytes_per_pic_denom */
    ue(&b, 1);                                          /* max_bits_per_mb_denom */
    ue(&b, 15);                                         /* log2_max_mv_length_horizontal */
    ue(&b, 15);                                         /* log2_max_mv_length_vertical */
    ue(&b, 0);                                          /* max_num_reorder_frames */
    ue(&b, pp->num_ref_frames);                         /* max_dec_frame_buffering */
    trailing(&b);
    if (b.overflow)
        return MTK_H264_E_PARAM;
    sps_len = nal(sps, 0x67, &b);

    /* ---- PPS (7.3.2.2) */
    memset(&b, 0, sizeof(b));
    ue(&b, pps_id);
    ue(&b, 0);                                          /* seq_parameter_set_id */
    put(&b, 1, pp->entropy_coding_mode_flag);
    put(&b, 1, pp->pic_order_present_flag);
    ue(&b, 0);                                          /* num_slice_groups_minus1 */
    ue(&b, pp->num_ref_idx_l0_active_minus1);
    ue(&b, pp->num_ref_idx_l1_active_minus1);
    put(&b, 1, V383_PP_GET(pp, V383_PP_WEIGHTED_PRED, 1));
    put(&b, 2, V383_PP_GET(pp, V383_PP_WEIGHTED_BIPRED_IDC, 2));
    se(&b, pp->pic_init_qp_minus26);
    se(&b, pp->pic_init_qs_minus26);
    se(&b, pp->chroma_qp_index_offset);
    put(&b, 1, pp->deblocking_filter_control_present_flag);
    put(&b, 1, V383_PP_GET(pp, V383_PP_CONSTRAINED_INTRA_PRED, 1));
    put(&b, 1, pp->redundant_pic_cnt_present_flag);
    if (t8x8 || scaling || pp->second_chroma_qp_index_offset != pp->chroma_qp_index_offset) {
        put(&b, 1, t8x8);
        put(&b, 1, scaling);                            /* pic_scaling_matrix_present_flag */
        if (scaling) {
            /* Every list sent: DXVA's are the ones in force. 4:4:4 would
             * need six 8x8 lists, of which DXVA has two. */
            lists = 6 + (t8x8 ? (chroma == 3 ? 6 : 2) : 0);
            if (chroma == 3 && t8x8)
                return MTK_H264_E_PARAM;
            for (i = 0; i < lists; i++) {
                put(&b, 1, 1);                          /* pic_scaling_list_present_flag */
                if (i < 6)
                    scaling_list(&b, qm->bScalingLists4x4[i], 16);
                else
                    scaling_list(&b, qm->bScalingLists8x8[i - 6], 64);
            }
        }
        se(&b, pp->second_chroma_qp_index_offset);
    }
    trailing(&b);
    if (b.overflow)
        return MTK_H264_E_PARAM;
    pps_len = nal(pps, 0x68, &b);

    if (sps_len != st->sps_len || memcmp(sps, st->sps, sps_len))
        r = MTK_H264_PS_SEND_SPS | MTK_H264_PS_SEND_PPS;
    else if (pps_len != st->pps_len || memcmp(pps, st->pps, pps_len))
        r = MTK_H264_PS_SEND_PPS;
    memcpy(st->sps, sps, sps_len);
    st->sps_len = sps_len;
    memcpy(st->pps, pps, pps_len);
    st->pps_len = pps_len;
    st->mbaff = mbaff;
    return r;
}

/* ---- the slice header's first fields */

typedef struct Reader {
    const uint8_t *p;
    size_t len, pos;    /* bytes; pos counts escaped bytes too */
    unsigned bit, zeros;
    uint8_t cur;
    int end;
} Reader;

static int get_bit(Reader *r)
{
    if (!r->bit) {
        if (r->pos >= r->len) {
            r->end = 1;
            return 0;
        }
        if (r->zeros >= 2 && r->p[r->pos] == 3) {
            r->zeros = 0;
            if (++r->pos >= r->len) {
                r->end = 1;
                return 0;
            }
        }
        r->cur = r->p[r->pos++];
        r->zeros = r->cur ? 0 : r->zeros + 1;
        r->bit = 8;
    }
    return (r->cur >> --r->bit) & 1;
}

static uint32_t get_ue(Reader *r)
{
    unsigned lz = 0, i;
    uint32_t v = 0;

    while (!get_bit(r)) {
        if (r->end || ++lz > 31) {
            r->end = 1;
            return 0;
        }
    }
    for (i = 0; i < lz; i++)
        v = v << 1 | (uint32_t)get_bit(r);
    return (uint32_t)((1ull << lz) - 1 + v);
}

int mtk_h264_slice_pps_id(const uint8_t *nal, size_t len, unsigned *pps_id)
{
    Reader r;
    unsigned type;

    if (!len)
        return -1;
    type = nal[0] & 0x1F;
    if (type != 1 && type != 5)
        return -1;
    memset(&r, 0, sizeof(r));
    r.p = nal + 1;
    r.len = len - 1;
    (void)get_ue(&r);                                   /* first_mb_in_slice */
    (void)get_ue(&r);                                   /* slice_type */
    *pps_id = get_ue(&r);
    return r.end || *pps_id > 255 ? -1 : 0;
}
