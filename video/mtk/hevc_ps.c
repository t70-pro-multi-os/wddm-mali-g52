// SPDX-License-Identifier: GPL-2.0
/*
 * hevc_ps.c - HEVC VPS, SPS and PPS from DXVA_PicParams_HEVC and
 * DXVA_Qmatrix_HEVC, and slice segment headers with the picture's
 * reference picture sets coded in them (hevc_ps.h). Written from ITU-T
 * H.265 (09/2023) clauses 7.3.1 to 7.3.6, 7.3.8.14 (byte alignment),
 * 8.3.2 and table A.8.
 */
#include <string.h>

#include "hevc_ps.h"

#define SUB_LAYERS_MINUS1       6       /* sps_max_sub_layers_minus1: any temporal id */

/* ---- writer: escaped as it is written (7.4.2) */

typedef struct Wr {
    uint8_t *out;
    size_t cap, n;
    unsigned acc, nacc, zeros;
    int overflow;
} Wr;

static void raw(Wr *w, unsigned v)
{
    if (w->n >= w->cap) {
        w->overflow = 1;
        return;
    }
    w->out[w->n++] = (uint8_t)v;
}

/* A start code (00 00 00 01, or 00 00 01) and the NAL header h0 h1, whose
 * second byte is never 0: what follows starts a new count of zeros. */
static void wr_start(Wr *w, uint8_t *out, size_t cap, int four, unsigned h0, unsigned h1)
{
    memset(w, 0, sizeof(*w));
    w->out = out;
    w->cap = cap;
    if (four)
        raw(w, 0);
    raw(w, 0);
    raw(w, 0);
    raw(w, 1);
    raw(w, h0);
    raw(w, h1);
}

static void put(Wr *w, unsigned n, uint32_t v)
{
    while (n--) {
        w->acc = (w->acc << 1) | ((v >> n) & 1);
        if (++w->nacc == 8) {
            unsigned b = w->acc & 0xFF;

            if (w->zeros >= 2 && b <= 3) {
                raw(w, 3);                      /* emulation_prevention_three_byte */
                w->zeros = 0;
            }
            raw(w, b);
            w->zeros = b ? 0 : w->zeros + 1;
            w->acc = 0;
            w->nacc = 0;
        }
    }
}

/* Values below 2^31 only. */
static void ue(Wr *w, uint32_t v)
{
    uint32_t x = v + 1;
    unsigned len = 0;

    while ((x >> len) > 1)
        len++;
    put(w, len, 0);
    put(w, len + 1, x);
}

static void se(Wr *w, int32_t v)
{
    ue(w, v > 0 ? 2u * (uint32_t)v - 1 : 2u * (uint32_t)-v);
}

/* rbsp_trailing_bits() or byte_alignment(): the last byte is never 0. */
static void trailing(Wr *w)
{
    put(w, 1, 1);
    while (w->nacc)
        put(w, 1, 0);
}

/* ---- reader of an escaped NAL unit payload */

typedef struct Rd {
    const uint8_t *p;
    size_t len, byte;
    size_t pos;                 /* RBSP bits read */
    unsigned bit, zeros;
    int err;
} Rd;

static unsigned rd1(Rd *r)
{
    unsigned v;

    if (!r->bit) {
        if (r->zeros >= 2 && r->byte < r->len && r->p[r->byte] == 3) {
            r->byte++;
            r->zeros = 0;
        }
        if (r->byte >= r->len) {
            r->err = 1;
            return 0;
        }
    }
    v = (r->p[r->byte] >> (7 - r->bit)) & 1;
    if (++r->bit == 8) {
        r->zeros = r->p[r->byte] ? 0 : r->zeros + 1;
        r->byte++;
        r->bit = 0;
    }
    r->pos++;
    return v;
}

static uint32_t rd(Rd *r, unsigned n)
{
    uint32_t v = 0;

    while (n--)
        v = (v << 1) | rd1(r);
    return v;
}

static uint32_t rd_ue(Rd *r)
{
    unsigned lz = 0;

    while (!rd1(r)) {
        if (r->err || ++lz > 31) {
            r->err = 1;
            return 0;
        }
    }
    return (uint32_t)(((uint64_t)1 << lz) - 1 + rd(r, lz));
}

static int32_t rd_se(Rd *r)
{
    uint32_t k = rd_ue(r);

    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

static void skip(Rd *r, uint64_t n)
{
    while (n && !r->err) {
        unsigned k = n > 32 ? 32 : (unsigned)n;

        rd(r, k);
        n -= k;
    }
}

static void copy(Wr *w, Rd *r, uint64_t n)
{
    while (n && !r->err) {
        unsigned k = n > 32 ? 32 : (unsigned)n;

        put(w, k, rd(r, k));
        n -= k;
    }
}

static unsigned ceil_log2(uint32_t v)
{
    unsigned b = 0;

    while (b < 32 && ((uint64_t)1 << b) < v)
        b++;
    return b;
}

/* ---- the picture */

static unsigned log2_min_cb(const V383_DXVA_PicParams_HEVC *pp)
{
    return pp->log2_min_luma_coding_block_size_minus3 + 3u;
}

static unsigned log2_ctb(const V383_DXVA_PicParams_HEVC *pp)
{
    return log2_min_cb(pp) + pp->log2_diff_max_min_luma_coding_block_size;
}

static unsigned width(const V383_DXVA_PicParams_HEVC *pp)
{
    return (unsigned)pp->PicWidthInMinCbsY << log2_min_cb(pp);
}

static unsigned height(const V383_DXVA_PicParams_HEVC *pp)
{
    return (unsigned)pp->PicHeightInMinCbsY << log2_min_cb(pp);
}

static unsigned ctbs_x(const V383_DXVA_PicParams_HEVC *pp)
{
    return (width(pp) + (1u << log2_ctb(pp)) - 1) >> log2_ctb(pp);
}

static unsigned ctbs_y(const V383_DXVA_PicParams_HEVC *pp)
{
    return (height(pp) + (1u << log2_ctb(pp)) - 1) >> log2_ctb(pp);
}

static unsigned log2_max_lsb(const V383_DXVA_PicParams_HEVC *pp)
{
    return V383_HEVC_LOG2_MAX_POC_LSB_MINUS4(pp) + 4;
}

/* What the slice headers' syntax depends on, in HEVC's ranges. */
static int check(const V383_DXVA_PicParams_HEVC *pp)
{
    unsigned min_cb = log2_min_cb(pp), ctb = log2_ctb(pp);
    unsigned min_tb = pp->log2_min_transform_block_size_minus2 + 2u;
    unsigned max_tb = min_tb + pp->log2_diff_max_min_transform_block_size;

    if (V383_HEVC_CHROMA_FORMAT_IDC(pp) != 1 || V383_HEVC_SEPARATE_COLOUR_PLANE(pp) ||
        V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp) > 2 || V383_HEVC_BIT_DEPTH_CHROMA_MINUS8(pp) > 2)
        return MTK_HEVC_E_PROFILE;
    if (ctb < 4 || ctb > 6 || min_tb >= min_cb || max_tb > (ctb < 5 ? ctb : 5) || !pp->PicWidthInMinCbsY ||
        !pp->PicHeightInMinCbsY || width(pp) > 16888 || height(pp) > 16888 || log2_max_lsb(pp) > 16 ||
        pp->sps_max_dec_pic_buffering_minus1 > 15 || pp->num_short_term_ref_pic_sets > 64 ||
        pp->num_long_term_ref_pics_sps > 32 || pp->max_transform_hierarchy_depth_inter > ctb - min_tb ||
        pp->max_transform_hierarchy_depth_intra > ctb - min_tb || pp->num_ref_idx_l0_default_active_minus1 > 14 ||
        pp->num_ref_idx_l1_default_active_minus1 > 14)
        return MTK_HEVC_E_PARAM;
    return 0;
}

/* ---- levels (table A.8, Main tier) */

static const struct {
    uint8_t idc, tile_rows, tile_cols;
    uint32_t max_luma_ps;
} levels[] = {
    { 30, 1, 1, 36864 },      { 60, 1, 1, 122880 },     { 63, 1, 1, 245760 },      { 90, 2, 2, 552960 },
    { 93, 3, 3, 983040 },     { 120, 5, 5, 2228224 },   { 123, 5, 5, 2228224 },    { 150, 11, 10, 8912896 },
    { 153, 11, 10, 8912896 }, { 156, 11, 10, 8912896 }, { 180, 22, 20, 35651584 }, { 183, 22, 20, 35651584 },
    { 186, 22, 20, 35651584 },
};

static unsigned level_for(unsigned w, unsigned h, unsigned dpb, unsigned rows, unsigned cols)
{
    unsigned i, n = sizeof(levels) / sizeof(levels[0]);
    uint64_t size = (uint64_t)w * h;

    for (i = 0; i < n; i++) {
        uint64_t max = levels[i].max_luma_ps;
        unsigned max_dpb = size <= max >> 2 ? 16 : size <= max >> 1 ? 12 : size <= (3 * max) >> 2 ? 8 : 6;

        if (size <= max && (uint64_t)w * w <= 8 * max && (uint64_t)h * h <= 8 * max && dpb <= max_dpb &&
            rows <= levels[i].tile_rows && cols <= levels[i].tile_cols)
            return levels[i].idc;
    }
    return levels[n - 1].idc;
}

/* profile_tier_level(1, SUB_LAYERS_MINUS1) (7.3.3). */
static void profile_tier_level(Wr *w, unsigned profile, unsigned level)
{
    unsigned j;

    put(w, 2, 0);                                       /* general_profile_space */
    put(w, 1, 0);                                       /* general_tier_flag: Main */
    put(w, 5, profile);
    for (j = 0; j < 32; j++)                            /* a Main 10 decoder decodes Main */
        put(w, 1, j == profile || (profile == 1 && j == 2));
    put(w, 4, 0);       /* progressive, interlaced, non-packed, frame only: not said */
    put(w, 32, 0);                                      /* general_reserved_zero_43bits */
    put(w, 11, 0);
    put(w, 1, 0);                                       /* general_reserved_zero_bit */
    put(w, 8, level);
    for (j = 0; j < SUB_LAYERS_MINUS1; j++)
        put(w, 2, 0);                   /* sub_layer_profile_present_flag, sub_layer_level_present_flag */
    for (j = SUB_LAYERS_MINUS1; j < 8; j++)
        put(w, 2, 0);                                   /* reserved_zero_2bits */
}

/* scaling_list_data() (7.3.4), every list coded: DXVA's lists are in the
 * order the syntax codes them (up-right diagonal). */
static void scaling_lists(Wr *w, const V383_DXVA_Qmatrix_HEVC *qm)
{
    unsigned size, m, i;

    for (size = 0; size < 4; size++)
        for (m = 0; m < 6; m += size == 3 ? 3 : 1) {
            const uint8_t *l = size == 0 ? qm->ucScalingLists0[m] : size == 1 ? qm->ucScalingLists1[m] :
                               size == 2 ? qm->ucScalingLists2[m] : qm->ucScalingLists3[m / 3];
            int next = 8;

            put(w, 1, 1);                               /* scaling_list_pred_mode_flag */
            if (size > 1) {
                next = size == 2 ? qm->ucScalingListDCCoefSizeID2[m] : qm->ucScalingListDCCoefSizeID3[m / 3];
                se(w, next - 8);                        /* scaling_list_dc_coef_minus8 */
            }
            for (i = 0; i < (size ? 64u : 16u); i++) {
                se(w, ((l[i] - next + 128) & 255) - 128);       /* scaling_list_delta_coef */
                next = l[i];
            }
        }
}

static int lists_valid(const V383_DXVA_Qmatrix_HEVC *qm)
{
    const uint8_t *p = &qm->ucScalingLists0[0][0];
    size_t i;

    /* Every entry and DC coefficient is 1 to 255; the structure is the
     * lists, then the DC coefficients, packed. */
    for (i = 0; i < sizeof(*qm); i++)
        if (!p[i])
            return 0;
    return 1;
}

void mtk_hevc_ps_init(MtkHevcPs *st)
{
    memset(st, 0, sizeof(*st));
}

int mtk_hevc_ps_build(MtkHevcPs *st, const V383_DXVA_PicParams_HEVC *pp, const V383_DXVA_Qmatrix_HEVC *qm,
                      unsigned visible_width, unsigned visible_height)
{
    Wr w;
    uint8_t vps[MTK_HEVC_VPS_BYTES], sps[MTK_HEVC_SPS_BYTES], pps[MTK_HEVC_PPS_BYTES];
    size_t vps_len, sps_len, pps_len;
    unsigned bd_luma = V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp), bd_chroma = V383_HEVC_BIT_DEPTH_CHROMA_MINUS8(pp);
    unsigned ctb = log2_ctb(pp), wd = width(pp), ht = height(pp);
    unsigned tiles = V383_HEVC_TILES_ENABLED(pp), uniform = V383_HEVC_UNIFORM_SPACING(pp);
    unsigned scaling = V383_HEVC_SCALING_LIST_ENABLED(pp), pcm = V383_HEVC_PCM_ENABLED(pp);
    unsigned profile, level, crop_x, crop_y, i, sum, dfc, rows = 1, cols = 1;
    int k = check(pp), r = 0;

    if (k)
        return k;
    profile = bd_luma || bd_chroma ? 2 : 1;
    if (pp->init_qp_minus26 < -(26 + 6 * (int)bd_luma) || pp->init_qp_minus26 > 25 ||
        pp->diff_cu_qp_delta_depth > pp->log2_diff_max_min_luma_coding_block_size || pp->pps_cb_qp_offset < -12 ||
        pp->pps_cb_qp_offset > 12 || pp->pps_cr_qp_offset < -12 || pp->pps_cr_qp_offset > 12 ||
        pp->pps_beta_offset_div2 < -6 || pp->pps_beta_offset_div2 > 6 || pp->pps_tc_offset_div2 < -6 ||
        pp->pps_tc_offset_div2 > 6 || pp->log2_parallel_merge_level_minus2 > ctb - 2 ||
        (scaling && qm && !lists_valid(qm)))
        return MTK_HEVC_E_PARAM;
    if (pcm && (V383_HEVC_PCM_BD_LUMA_MINUS1(pp) + 1 > bd_luma + 8 ||
                V383_HEVC_PCM_BD_CHROMA_MINUS1(pp) + 1 > bd_chroma + 8 ||
                V383_HEVC_LOG2_MIN_PCM_CB_MINUS3(pp) + 3 > (ctb < 5 ? ctb : 5) ||
                V383_HEVC_LOG2_MIN_PCM_CB_MINUS3(pp) + 3 + V383_HEVC_LOG2_DIFF_MAX_MIN_PCM_CB(pp) > (ctb < 5 ? ctb : 5)))
        return MTK_HEVC_E_PARAM;
    if (tiles) {
        cols = pp->num_tile_columns_minus1 + 1u;
        rows = pp->num_tile_rows_minus1 + 1u;
        if (cols > 20 || rows > 22 || cols > ctbs_x(pp) || rows > ctbs_y(pp))
            return MTK_HEVC_E_PARAM;
        if (!uniform) {
            for (i = 0, sum = 0; i + 1 < cols; i++)
                sum += pp->column_width_minus1[i] + 1u;
            if (sum >= ctbs_x(pp))
                return MTK_HEVC_E_PARAM;
            for (i = 0, sum = 0; i + 1 < rows; i++)
                sum += pp->row_height_minus1[i] + 1u;
            if (sum >= ctbs_y(pp))
                return MTK_HEVC_E_PARAM;
        }
    }
    level = level_for(wd, ht, pp->sps_max_dec_pic_buffering_minus1 + 1u, rows, cols);

    /* ---- VPS (7.3.2.1) */
    wr_start(&w, vps, sizeof(vps), 1, 32 << 1, 1);
    put(&w, 4, 0);                                      /* vps_video_parameter_set_id */
    put(&w, 1, 1);                                      /* vps_base_layer_internal_flag */
    put(&w, 1, 1);                                      /* vps_base_layer_available_flag */
    put(&w, 6, 0);                                      /* vps_max_layers_minus1 */
    put(&w, 3, SUB_LAYERS_MINUS1);
    put(&w, 1, 0);                                      /* vps_temporal_id_nesting_flag */
    put(&w, 16, 0xFFFF);                                /* vps_reserved_0xffff_16bits */
    profile_tier_level(&w, profile, level);
    put(&w, 1, 0);                      /* vps_sub_layer_ordering_info_present_flag: one for all */
    ue(&w, pp->sps_max_dec_pic_buffering_minus1);
    ue(&w, 0);                                          /* vps_max_num_reorder_pics */
    ue(&w, 0);                                          /* vps_max_latency_increase_plus1 */
    put(&w, 6, 0);                                      /* vps_max_layer_id */
    ue(&w, 0);                                          /* vps_num_layer_sets_minus1 */
    put(&w, 1, 0);                                      /* vps_timing_info_present_flag */
    put(&w, 1, 0);                                      /* vps_extension_flag */
    trailing(&w);
    if (w.overflow)
        return MTK_HEVC_E_PARAM;
    vps_len = w.n;

    /* ---- SPS (7.3.2.2) */
    wr_start(&w, sps, sizeof(sps), 1, 33 << 1, 1);
    put(&w, 4, 0);                                      /* sps_video_parameter_set_id */
    put(&w, 3, SUB_LAYERS_MINUS1);
    put(&w, 1, 0);                                      /* sps_temporal_id_nesting_flag */
    profile_tier_level(&w, profile, level);
    ue(&w, 0);                                          /* sps_seq_parameter_set_id */
    ue(&w, 1);                                          /* chroma_format_idc: 4:2:0 */
    ue(&w, wd);
    ue(&w, ht);
    /* The conformance window in chroma samples (SubWidthC, SubHeightC 2). */
    crop_x = visible_width && visible_width <= wd ? (wd - visible_width) / 2 : 0;
    crop_y = visible_height && visible_height <= ht ? (ht - visible_height) / 2 : 0;
    put(&w, 1, crop_x || crop_y);                       /* conformance_window_flag */
    if (crop_x || crop_y) {
        ue(&w, 0);
        ue(&w, crop_x);
        ue(&w, 0);
        ue(&w, crop_y);
    }
    ue(&w, bd_luma);
    ue(&w, bd_chroma);
    ue(&w, log2_max_lsb(pp) - 4);
    put(&w, 1, 0);                      /* sps_sub_layer_ordering_info_present_flag: one for all */
    ue(&w, pp->sps_max_dec_pic_buffering_minus1);
    ue(&w, 0);                                          /* sps_max_num_reorder_pics */
    ue(&w, 0);                                          /* sps_max_latency_increase_plus1 */
    ue(&w, pp->log2_min_luma_coding_block_size_minus3);
    ue(&w, pp->log2_diff_max_min_luma_coding_block_size);
    ue(&w, pp->log2_min_transform_block_size_minus2);
    ue(&w, pp->log2_diff_max_min_transform_block_size);
    ue(&w, pp->max_transform_hierarchy_depth_inter);
    ue(&w, pp->max_transform_hierarchy_depth_intra);
    put(&w, 1, scaling);
    if (scaling)
        put(&w, 1, 0);                  /* sps_scaling_list_data_present_flag: the PPS has them */
    put(&w, 1, V383_HEVC_AMP_ENABLED(pp));
    put(&w, 1, V383_HEVC_SAO_ENABLED(pp));
    put(&w, 1, pcm);
    if (pcm) {
        put(&w, 4, V383_HEVC_PCM_BD_LUMA_MINUS1(pp));
        put(&w, 4, V383_HEVC_PCM_BD_CHROMA_MINUS1(pp));
        ue(&w, V383_HEVC_LOG2_MIN_PCM_CB_MINUS3(pp));
        ue(&w, V383_HEVC_LOG2_DIFF_MAX_MIN_PCM_CB(pp));
        put(&w, 1, V383_HEVC_PCM_LOOP_FILTER_DISABLED(pp));
    }
    ue(&w, 0);                          /* num_short_term_ref_pic_sets: the slices code theirs */
    put(&w, 1, V383_HEVC_LONG_TERM_REFS_PRESENT(pp));
    if (V383_HEVC_LONG_TERM_REFS_PRESENT(pp))
        ue(&w, 0);                                      /* num_long_term_ref_pics_sps */
    put(&w, 1, V383_HEVC_SPS_TEMPORAL_MVP(pp));
    put(&w, 1, V383_HEVC_STRONG_INTRA_SMOOTHING(pp));
    put(&w, 1, 0);                                      /* vui_parameters_present_flag */
    put(&w, 1, 0);                                      /* sps_extension_present_flag */
    trailing(&w);
    if (w.overflow)
        return MTK_HEVC_E_PARAM;
    sps_len = w.n;

    /* ---- PPS (7.3.2.3) */
    wr_start(&w, pps, sizeof(pps), 1, 34 << 1, 1);
    ue(&w, 0);                                          /* pps_pic_parameter_set_id */
    ue(&w, 0);                                          /* pps_seq_parameter_set_id */
    put(&w, 1, V383_HEVC_DEPENDENT_SLICES(pp));
    put(&w, 1, V383_HEVC_OUTPUT_FLAG_PRESENT(pp));
    put(&w, 3, V383_HEVC_NUM_EXTRA_SH_BITS(pp));
    put(&w, 1, V383_HEVC_SIGN_DATA_HIDING(pp));
    put(&w, 1, V383_HEVC_CABAC_INIT_PRESENT(pp));
    ue(&w, pp->num_ref_idx_l0_default_active_minus1);
    ue(&w, pp->num_ref_idx_l1_default_active_minus1);
    se(&w, pp->init_qp_minus26);
    put(&w, 1, V383_HEVC_CONSTRAINED_INTRA_PRED(pp));
    put(&w, 1, V383_HEVC_TRANSFORM_SKIP(pp));
    put(&w, 1, V383_HEVC_CU_QP_DELTA(pp));
    if (V383_HEVC_CU_QP_DELTA(pp))
        ue(&w, pp->diff_cu_qp_delta_depth);
    se(&w, pp->pps_cb_qp_offset);
    se(&w, pp->pps_cr_qp_offset);
    put(&w, 1, V383_HEVC_SLICE_CHROMA_QP_OFFSETS(pp));
    put(&w, 1, V383_HEVC_WEIGHTED_PRED(pp));
    put(&w, 1, V383_HEVC_WEIGHTED_BIPRED(pp));
    put(&w, 1, V383_HEVC_TRANSQUANT_BYPASS(pp));
    put(&w, 1, tiles);
    put(&w, 1, V383_HEVC_ENTROPY_CODING_SYNC(pp));
    if (tiles) {
        ue(&w, cols - 1);
        ue(&w, rows - 1);
        put(&w, 1, uniform);
        if (!uniform) {
            for (i = 0; i + 1 < cols; i++)
                ue(&w, pp->column_width_minus1[i]);
            for (i = 0; i + 1 < rows; i++)
                ue(&w, pp->row_height_minus1[i]);
        }
        put(&w, 1, V383_HEVC_LF_ACROSS_TILES(pp));
    }
    put(&w, 1, V383_HEVC_LF_ACROSS_SLICES(pp));
    dfc = V383_HEVC_DEBLOCKING_OVERRIDE(pp) || V383_HEVC_DEBLOCKING_DISABLED(pp) || pp->pps_beta_offset_div2 ||
          pp->pps_tc_offset_div2;
    put(&w, 1, dfc);                                    /* deblocking_filter_control_present_flag */
    if (dfc) {
        put(&w, 1, V383_HEVC_DEBLOCKING_OVERRIDE(pp));
        put(&w, 1, V383_HEVC_DEBLOCKING_DISABLED(pp));
        if (!V383_HEVC_DEBLOCKING_DISABLED(pp)) {
            se(&w, pp->pps_beta_offset_div2);
            se(&w, pp->pps_tc_offset_div2);
        }
    }
    put(&w, 1, scaling && qm);                          /* pps_scaling_list_data_present_flag */
    if (scaling && qm)
        scaling_lists(&w, qm);
    put(&w, 1, V383_HEVC_LISTS_MODIFICATION(pp));
    ue(&w, pp->log2_parallel_merge_level_minus2);
    put(&w, 1, V383_HEVC_SH_EXTENSION_PRESENT(pp));
    put(&w, 1, 0);                                      /* pps_extension_present_flag */
    trailing(&w);
    if (w.overflow)
        return MTK_HEVC_E_PARAM;
    pps_len = w.n;

    if (vps_len != st->vps_len || memcmp(vps, st->vps, vps_len) || sps_len != st->sps_len ||
        memcmp(sps, st->sps, sps_len))
        r = MTK_HEVC_PS_SEND_VPS | MTK_HEVC_PS_SEND_SPS | MTK_HEVC_PS_SEND_PPS;
    else if (pps_len != st->pps_len || memcmp(pps, st->pps, pps_len))
        r = MTK_HEVC_PS_SEND_PPS;
    memcpy(st->vps, vps, vps_len);
    memcpy(st->sps, sps, sps_len);
    memcpy(st->pps, pps, pps_len);
    st->vps_len = vps_len;
    st->sps_len = sps_len;
    st->pps_len = pps_len;
    return r;
}

/* ---- the picture's references, as DXVA states them */

static int ref_valid(const V383_DXVA_PicParams_HEVC *pp, unsigned i)
{
    return i < 15 && pp->RefPicList[i].bPicEntry != 0xFF && pp->RefPicList[i].bPicEntry != 0x7F;
}

static unsigned list_len(const unsigned char *l)
{
    unsigned n = 0;

    while (n < 8 && l[n] != 0xFF)
        n++;
    return n;
}

static int in_list(const unsigned char *l, unsigned i)
{
    unsigned k, n = list_len(l);

    for (k = 0; k < n; k++)
        if (l[k] == i)
            return 1;
    return 0;
}

/* NumPicTotalCurr (7-55). */
static unsigned total_curr(const V383_DXVA_PicParams_HEVC *pp)
{
    return list_len(pp->RefPicSetStCurrBefore) + list_len(pp->RefPicSetStCurrAfter) +
           list_len(pp->RefPicSetLtCurr);
}

/* The pictures of the reference picture set: the DPB holds them and the
 * picture (C.4). */
static unsigned refs(const V383_DXVA_PicParams_HEVC *pp)
{
    unsigned i, n = 0;

    for (i = 0; i < 15; i++)
        n += (unsigned)ref_valid(pp, i);
    return n;
}

/* Each entry of a current list names a reference of its kind, on its side
 * of the picture, in the order the decoder derives them (closest first). */
static int lists_consistent(const V383_DXVA_PicParams_HEVC *pp)
{
    const unsigned char *l[3] = { pp->RefPicSetStCurrBefore, pp->RefPicSetStCurrAfter, pp->RefPicSetLtCurr };
    unsigned k, i, j;

    for (k = 0; k < 3; k++)
        for (i = 0; i < list_len(l[k]); i++) {
            unsigned x = l[k][i];
            int d;

            if (!ref_valid(pp, x) || V383_PIC_FLAG(pp->RefPicList[x]) != (k == 2))
                return 0;
            for (j = 0; j < 3; j++)
                if (in_list(l[j], x) && (j != k || l[k][i] != x))
                    return 0;
            for (j = 0; j < i; j++)
                if (l[k][j] == x)
                    return 0;
            if (k == 2)
                continue;
            d = pp->PicOrderCntValList[x] - pp->CurrPicOrderCntVal;
            if (k == 0 ? d >= 0 : d <= 0)
                return 0;
            if (i && (k == 0 ? pp->PicOrderCntValList[l[k][i - 1]] <= pp->PicOrderCntValList[x] :
                               pp->PicOrderCntValList[l[k][i - 1]] >= pp->PicOrderCntValList[x]))
                return 0;
        }
    return 1;
}

/* st_ref_pic_set(0) (7.3.7): every short-term picture of RefPicList,
 * used when it is in RefPicSetStCurrBefore or After. */
static int put_st_rps(Wr *w, const V383_DXVA_PicParams_HEVC *pp)
{
    int neg[16], pos[16];
    unsigned char nu[16], pu[16];
    unsigned nn = 0, np = 0, i, a;
    int prev;

    for (i = 0; i < 15; i++) {
        int64_t d;
        unsigned char used;

        if (!ref_valid(pp, i) || V383_PIC_FLAG(pp->RefPicList[i]))
            continue;
        d = (int64_t)pp->PicOrderCntValList[i] - pp->CurrPicOrderCntVal;
        if (d == 0 || d < -32768 || d > 32768)
            return MTK_HEVC_E_REFS;
        used = (unsigned char)(in_list(pp->RefPicSetStCurrBefore, i) || in_list(pp->RefPicSetStCurrAfter, i));
        /* s0 closest first (decreasing), s1 closest first (increasing). */
        if (d < 0) {
            for (a = nn++; a && neg[a - 1] < d; a--) {
                neg[a] = neg[a - 1];
                nu[a] = nu[a - 1];
            }
            neg[a] = (int)d;
            nu[a] = used;
        } else {
            for (a = np++; a && pos[a - 1] > d; a--) {
                pos[a] = pos[a - 1];
                pu[a] = pu[a - 1];
            }
            pos[a] = (int)d;
            pu[a] = used;
        }
    }
    ue(w, nn);                                          /* num_negative_pics */
    ue(w, np);                                          /* num_positive_pics */
    for (i = 0, prev = 0; i < nn; prev = neg[i++]) {
        if (neg[i] == prev)
            return MTK_HEVC_E_REFS;
        ue(w, (uint32_t)(prev - neg[i] - 1));           /* delta_poc_s0_minus1 */
        put(w, 1, nu[i]);
    }
    for (i = 0, prev = 0; i < np; prev = pos[i++]) {
        if (pos[i] == prev)
            return MTK_HEVC_E_REFS;
        ue(w, (uint32_t)(pos[i] - prev - 1));           /* delta_poc_s1_minus1 */
        put(w, 1, pu[i]);
    }
    return 0;
}

/* Whether no other reference, nor the picture, has picture order count
 * LSBs lsb: then they alone find the reference (8.3.2). */
static int lsb_alone(const V383_DXVA_PicParams_HEVC *pp, unsigned x, uint32_t mask)
{
    unsigned i;

    if (((uint32_t)pp->CurrPicOrderCntVal & mask) == ((uint32_t)pp->PicOrderCntValList[x] & mask))
        return 0;
    for (i = 0; i < 15; i++)
        if (i != x && ref_valid(pp, i) &&
            ((uint32_t)pp->PicOrderCntValList[i] & mask) == ((uint32_t)pp->PicOrderCntValList[x] & mask))
            return 0;
    return 1;
}

/* The long-term pictures, coded in the slice header (num_long_term_sps
 * absent: the SPS has none). RefPicSetLtCurr's in its order, which is
 * RefPicList0's; the others merged in where their MSB cycles keep the
 * coded deltas (7-52) from going negative. A picture found by its full
 * picture order count when it can be, by its LSBs when those find it
 * alone. */
static int put_lt(Wr *w, const V383_DXVA_PicParams_HEVC *pp, uint32_t slice_lsb)
{
    unsigned bits = log2_max_lsb(pp), n_curr = list_len(pp->RefPicSetLtCurr), n_foll = 0, n = 0, i, a, f;
    uint32_t mask = (1u << bits) - 1;
    unsigned curr[8], foll[15], order[23];
    int64_t cycle[15], cur_msb, run = 0;

    for (i = 0; i < n_curr; i++)
        curr[i] = pp->RefPicSetLtCurr[i];
    cur_msb = (int64_t)pp->CurrPicOrderCntVal - (int64_t)((uint32_t)pp->CurrPicOrderCntVal & mask);
    for (i = 0; i < 15; i++) {
        if (!ref_valid(pp, i) || !V383_PIC_FLAG(pp->RefPicList[i]))
            continue;
        cycle[i] = (cur_msb - ((int64_t)pp->PicOrderCntValList[i] -
                               (int64_t)((uint32_t)pp->PicOrderCntValList[i] & mask))) >> bits;
        if (in_list(pp->RefPicSetLtCurr, i))
            continue;
        for (a = n_foll++; a && cycle[foll[a - 1]] > cycle[i]; a--)
            foll[a] = foll[a - 1];
        foll[a] = i;
    }
    if (n_curr + n_foll && (((uint32_t)pp->CurrPicOrderCntVal - slice_lsb) & mask))
        return MTK_HEVC_E_REFS;         /* DXVA's count is not the stream's: the LSBs would miss */
    for (i = 0, f = 0; i < n_curr || f < n_foll;)
        order[n++] = f < n_foll && (i == n_curr || cycle[foll[f]] <= cycle[curr[i]]) ? foll[f++] : curr[i++];
    ue(w, n);                                           /* num_long_term_pics */
    for (i = 0; i < n; i++) {
        unsigned x = order[i];

        put(w, bits, (uint32_t)pp->PicOrderCntValList[x] & mask);      /* poc_lsb_lt */
        put(w, 1, in_list(pp->RefPicSetLtCurr, x));     /* used_by_curr_pic_lt_flag */
        if (cycle[x] >= run && cycle[x] - run < 0x7FFFFFFF) {
            put(w, 1, 1);                               /* delta_poc_msb_present_flag */
            ue(w, (uint32_t)(cycle[x] - run));          /* delta_poc_msb_cycle_lt */
            run = cycle[x];
        } else if (lsb_alone(pp, x, mask)) {
            put(w, 1, 0);
        } else {
            return MTK_HEVC_E_REFS;
        }
    }
    return 0;
}

/* ---- slice segment headers (7.3.6) */

/* Skips st_ref_pic_set(num_short_term_ref_pic_sets) of a slice header. */
static void skip_st_rps(Rd *r, const V383_DXVA_PicParams_HEVC *pp)
{
    unsigned i, n;

    if (pp->num_short_term_ref_pic_sets && rd1(r)) {   /* inter_ref_pic_set_prediction_flag */
        if (rd_ue(r) >= pp->num_short_term_ref_pic_sets)        /* delta_idx_minus1 */
            r->err = 1;
        rd1(r);                                         /* delta_rps_sign */
        if (rd_ue(r) > 32767)                           /* abs_delta_rps_minus1 */
            r->err = 1;
        /* NumDeltaPocs[RefRpsIdx], which DXVA carries for this. */
        for (i = 0; i <= pp->ucNumDeltaPocsOfRefRpsIdx && !r->err; i++)
            if (!rd1(r))                                /* used_by_curr_pic_flag */
                rd1(r);                                 /* use_delta_flag */
        return;
    }
    n = rd_ue(r);                                       /* num_negative_pics */
    n += rd_ue(r);                                      /* num_positive_pics */
    if (n > 16) {
        r->err = 1;
        return;
    }
    for (i = 0; i < n; i++) {
        rd_ue(r);                                       /* delta_poc_sX_minus1 */
        rd1(r);                                         /* used_by_curr_pic_sX_flag */
    }
}

static void skip_lt(Rd *r, const V383_DXVA_PicParams_HEVC *pp)
{
    unsigned i, n_sps = 0, n;

    if (pp->num_long_term_ref_pics_sps)
        n_sps = rd_ue(r);                               /* num_long_term_sps */
    n = rd_ue(r);                                       /* num_long_term_pics */
    if (n_sps > pp->num_long_term_ref_pics_sps || n > 32 || n_sps + n > 32) {
        r->err = 1;
        return;
    }
    for (i = 0; i < n_sps + n; i++) {
        if (i < n_sps)
            rd(r, ceil_log2(pp->num_long_term_ref_pics_sps));  /* lt_idx_sps */
        else
            rd(r, log2_max_lsb(pp) + 1);                /* poc_lsb_lt, used_by_curr_pic_lt_flag */
        if (rd1(r))                                     /* delta_poc_msb_present_flag */
            rd_ue(r);                                   /* delta_poc_msb_cycle_lt */
    }
}

static void skip_weights(Rd *r, unsigned b_slice, unsigned l0, unsigned l1)
{
    unsigned list, i, j, n, lf[15], cf[15];

    if (rd_ue(r) > 7)                                   /* luma_log2_weight_denom */
        r->err = 1;
    rd_se(r);                                           /* delta_chroma_log2_weight_denom */
    for (list = 0; list < (b_slice ? 2u : 1u); list++) {
        n = (list ? l1 : l0) + 1;
        for (i = 0; i < n; i++)
            lf[i] = rd1(r);                             /* luma_weight_lX_flag */
        for (i = 0; i < n; i++)
            cf[i] = rd1(r);                             /* chroma_weight_lX_flag */
        for (i = 0; i < n; i++) {
            if (lf[i]) {
                rd_se(r);
                rd_se(r);
            }
            for (j = 0; cf[i] && j < 2; j++) {
                rd_se(r);
                rd_se(r);
            }
        }
    }
}

long mtk_hevc_slice(const V383_DXVA_PicParams_HEVC *pp, const uint8_t *nal, size_t len, uint8_t *out,
                    size_t cap)
{
    Wr w;
    Rd r, mark;
    unsigned type, first, dependent = 0, slice_type = 2, tmvp = 0, sao_luma = 0, sao_chroma = 0, disabled;
    unsigned ctbs, l0, l1, n, b, i;
    size_t end, data;
    int k = check(pp);

    if (k)
        return k;
    if (len < 3)
        return MTK_HEVC_E_SLICE;
    type = (nal[0] >> 1) & 0x3F;
    if ((nal[0] & 0x81) || (nal[1] >> 3) || !(nal[1] & 7) || type > 21 || (type > 9 && type < 16))
        return MTK_HEVC_E_SLICE;        /* a slice segment of the base layer only */
    ctbs = ctbs_x(pp) * ctbs_y(pp);

    memset(&r, 0, sizeof(r));
    r.p = nal + 2;
    r.len = len - 2;
    wr_start(&w, out, cap, 0, nal[0], nal[1]);
    first = rd1(&r);
    put(&w, 1, first);                                  /* first_slice_segment_in_pic_flag */
    if (type >= 16)
        put(&w, 1, rd1(&r));                            /* no_output_of_prior_pics_flag */
    if (rd_ue(&r) > 63)                                 /* slice_pic_parameter_set_id */
        return MTK_HEVC_E_SLICE;
    ue(&w, 0);
    if (!first) {
        if (V383_HEVC_DEPENDENT_SLICES(pp)) {
            dependent = rd1(&r);
            put(&w, 1, dependent);
        }
        b = ceil_log2(ctbs);
        i = rd(&r, b);                                  /* slice_segment_address */
        if (!i || i >= ctbs)
            return MTK_HEVC_E_SLICE;
        put(&w, b, i);
    }
    if (!dependent) {
        copy(&w, &r, V383_HEVC_NUM_EXTRA_SH_BITS(pp)); /* slice_reserved_flag */
        slice_type = rd_ue(&r);
        if (slice_type > 2)
            return MTK_HEVC_E_SLICE;
        ue(&w, slice_type);
        if (V383_HEVC_OUTPUT_FLAG_PRESENT(pp))
            copy(&w, &r, 1);                            /* pic_output_flag */
        if (type != 19 && type != 20) {                 /* not IDR */
            uint32_t lsb = rd(&r, log2_max_lsb(pp));

            put(&w, log2_max_lsb(pp), lsb);             /* slice_pic_order_cnt_lsb */
            if (!rd1(&r))                               /* short_term_ref_pic_set_sps_flag */
                skip_st_rps(&r, pp);
            else if (!pp->num_short_term_ref_pic_sets)
                return MTK_HEVC_E_SLICE;
            else if (rd(&r, ceil_log2(pp->num_short_term_ref_pic_sets)) >= pp->num_short_term_ref_pic_sets)
                return MTK_HEVC_E_SLICE;                /* short_term_ref_pic_set_idx */
            if (r.err)
                return MTK_HEVC_E_SLICE;
            if (!lists_consistent(pp) || refs(pp) > pp->sps_max_dec_pic_buffering_minus1)
                return MTK_HEVC_E_REFS;
            put(&w, 1, 0);
            k = put_st_rps(&w, pp);
            if (k)
                return k;
            if (V383_HEVC_LONG_TERM_REFS_PRESENT(pp)) {
                skip_lt(&r, pp);
                if (r.err)
                    return MTK_HEVC_E_SLICE;
                k = put_lt(&w, pp, lsb);
                if (k)
                    return k;
            } else if (list_len(pp->RefPicSetLtCurr)) {
                return MTK_HEVC_E_REFS;
            }
            if (V383_HEVC_SPS_TEMPORAL_MVP(pp)) {
                tmvp = rd1(&r);                         /* slice_temporal_mvp_enabled_flag */
                put(&w, 1, tmvp);
            }
        }
    }
    if (r.err)
        return MTK_HEVC_E_SLICE;

    /* The rest of the header goes as it is: find its end. */
    mark = r;
    if (!dependent) {
        if (V383_HEVC_SAO_ENABLED(pp)) {
            sao_luma = rd1(&r);
            sao_chroma = rd1(&r);
        }
        if (slice_type != 2) {                          /* P or B */
            l0 = pp->num_ref_idx_l0_default_active_minus1;
            l1 = pp->num_ref_idx_l1_default_active_minus1;
            if (rd1(&r)) {                              /* num_ref_idx_active_override_flag */
                l0 = rd_ue(&r);
                if (!slice_type)
                    l1 = rd_ue(&r);
            }
            if (l0 > 14 || l1 > 14)
                return MTK_HEVC_E_SLICE;
            n = total_curr(pp);
            if (V383_HEVC_LISTS_MODIFICATION(pp) && n > 1) {
                b = ceil_log2(n);
                if (rd1(&r))                            /* ref_pic_list_modification_flag_l0 */
                    skip(&r, (uint64_t)(l0 + 1) * b);
                if (!slice_type && rd1(&r))
                    skip(&r, (uint64_t)(l1 + 1) * b);
            }
            if (!slice_type)
                rd1(&r);                                /* mvd_l1_zero_flag */
            if (V383_HEVC_CABAC_INIT_PRESENT(pp))
                rd1(&r);                                /* cabac_init_flag */
            if (tmvp) {
                unsigned from_l0 = slice_type ? 1 : rd1(&r);

                if ((from_l0 && l0) || (!from_l0 && l1))
                    rd_ue(&r);                          /* collocated_ref_idx */
            }
            if ((V383_HEVC_WEIGHTED_PRED(pp) && slice_type == 1) || (V383_HEVC_WEIGHTED_BIPRED(pp) && !slice_type))
                skip_weights(&r, !slice_type, l0, l1);
            rd_ue(&r);                                  /* five_minus_max_num_merge_cand */
        }
        rd_se(&r);                                      /* slice_qp_delta */
        if (V383_HEVC_SLICE_CHROMA_QP_OFFSETS(pp)) {
            rd_se(&r);
            rd_se(&r);
        }
        disabled = V383_HEVC_DEBLOCKING_DISABLED(pp);
        if (V383_HEVC_DEBLOCKING_OVERRIDE(pp) && rd1(&r)) {    /* deblocking_filter_override_flag */
            disabled = rd1(&r);
            if (!disabled) {
                rd_se(&r);
                rd_se(&r);
            }
        }
        if (V383_HEVC_LF_ACROSS_SLICES(pp) && (sao_luma || sao_chroma || !disabled))
            rd1(&r);                            /* slice_loop_filter_across_slices_enabled_flag */
    }
    if (V383_HEVC_TILES_ENABLED(pp) || V383_HEVC_ENTROPY_CODING_SYNC(pp)) {
        n = rd_ue(&r);                                  /* num_entry_point_offsets */
        if (n >= ctbs)
            return MTK_HEVC_E_SLICE;
        if (n) {
            b = rd_ue(&r) + 1;                          /* offset_len_minus1 */
            if (b > 32)
                return MTK_HEVC_E_SLICE;
            skip(&r, (uint64_t)n * b);
        }
    }
    if (V383_HEVC_SH_EXTENSION_PRESENT(pp)) {
        n = rd_ue(&r);
        if (n > 256)
            return MTK_HEVC_E_SLICE;
        skip(&r, 8ull * n);
    }
    end = r.pos;
    if (rd1(&r) != 1)                                   /* alignment_bit_equal_to_one */
        return MTK_HEVC_E_SLICE;
    while (r.bit)
        if (rd1(&r))
            return MTK_HEVC_E_SLICE;
    if (r.err)
        return MTK_HEVC_E_SLICE;
    data = 2 + r.byte;          /* the aligned byte is not 0: no escape byte comes next */

    copy(&w, &mark, end - mark.pos);
    trailing(&w);
    if (w.overflow || w.n + (len - data) > cap)
        return MTK_HEVC_E_SPACE;
    memcpy(out + w.n, nal + data, len - data);
    return (long)(w.n + (len - data));
}
