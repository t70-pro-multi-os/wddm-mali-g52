// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 backend's HEVC access units (video/mtk/mtk_vdec.c, the sets
 * and slice headers from video/mtk/hevc_ps.c) on the host, as test.c does
 * for H.264: every picture of a stream, as the repository's HEVC parser
 * turns it into DXVA, gets its VPS, SPS and PPS written from the DXVA
 * values alone and each slice segment header written again with the
 * picture's reference picture sets in it. The rebuilt stream is parsed
 * again, and every picture must give the same DXVA: the same picture
 * parameters but for the SPS's sets (the rebuilt SPS has none) and the
 * order of the parser's own surfaces, the same references by picture
 * order count, in the same current lists, the same scaling lists, as
 * many slices; and the slice headers so written are written again to
 * the same bytes. `make ffmpeg-check` also decodes both streams.
 *
 * --perturb changes values the slice headers do not depend on (QPs,
 * chroma offsets, tools, deblocking offsets, the merge level, the DPB
 * size, the scaling lists) before the sets are built, and the rebuilt
 * stream must give the changed values.
 *
 * Without a stream: refusals, every picture size with the escaping
 * checked, random sets with the tools no test stream has (tiles, PCM,
 * extra slice header bits, output flags, header extensions) read back by
 * the parser with an IDR slice, and slice headers with long-term
 * pictures, which no test stream has either, read back by the reader
 * below (8.3.2).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../tools/windows/vdectest/hevcparse.h"
#include "../../video/mtk/mtk_vdec.h"
#include "common.h"

typedef struct HRec {
    V383_DXVA_PicParams_HEVC pp;
    V383_DXVA_Qmatrix_HEVC qm;
    unsigned slices;
    unsigned crop[4];
} HRec;

typedef struct HCtx {
    MtkVdec v;
    HRec *rec;
    size_t nrec, cap, checked;
    Buf out, plan;
    unsigned sps_sent, pps_sent;
    int perturb;
    uint32_t seed;
    int failed;
} HCtx;

/* A NAL unit's bytes after its header (from, for a set behind its 4-byte
 * start code: 6) are escaped (7.4.2): no 00 00 00, 00 00 01 or 00 00 02,
 * every 00 00 03 an emulation_prevention_three_byte before a byte of 3 or
 * less, and the last byte not 0. HEVC's VPS and SPS always need escaping
 * (general_reserved_zero_43bits). */
static int escaped_ok(const uint8_t *nal, size_t from, size_t len)
{
    size_t i;

    if (len <= from || !nal[len - 1])
        return 0;
    for (i = from; i + 2 < len; i++)
        if (!nal[i] && !nal[i + 1]) {
            if (nal[i + 2] < 3 || (nal[i + 2] == 3 && i + 3 < len && nal[i + 3] > 3))
                return 0;
            if (nal[i + 2] == 3)
                i += 2;
        }
    return 1;
}

#define SETS_OK(st) (escaped_ok((st)->vps, 6, (st)->vps_len) && escaped_ok((st)->sps, 6, (st)->sps_len) && \
                     escaped_ok((st)->pps, 6, (st)->pps_len))

static unsigned rnd(HCtx *c, unsigned n)
{
    c->seed = c->seed * 1664525u + 1013904223u;
    return (c->seed >> 8) % n;
}

#define FLIP(word, bit) ((word) ^= 1u << (bit))

/* Values the slice headers do not depend on. */
static void perturb(HCtx *c, V383_DXVA_PicParams_HEVC *pp, V383_DXVA_Qmatrix_HEVC *qm)
{
    unsigned bd = V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp), i;
    uint8_t *l;

    pp->init_qp_minus26 = (signed char)((int)rnd(c, 52 + 6 * bd) - 26 - 6 * (int)bd);
    pp->pps_cb_qp_offset = (signed char)((int)rnd(c, 25) - 12);
    pp->pps_cr_qp_offset = (signed char)((int)rnd(c, 25) - 12);
    if (rnd(c, 2))
        FLIP(pp->dwCodingSettingPicturePropertyFlags, 0);      /* constrained_intra_pred_flag */
    if (rnd(c, 2))
        FLIP(pp->dwCodingSettingPicturePropertyFlags, 1);      /* transform_skip_enabled_flag */
    if (rnd(c, 2))
        FLIP(pp->dwCodingParamToolFlags, 25);                   /* sign_data_hiding_enabled_flag */
    if (rnd(c, 2))
        FLIP(pp->dwCodingParamToolFlags, 19);                   /* strong_intra_smoothing_enabled_flag */
    if (rnd(c, 2))
        FLIP(pp->dwCodingParamToolFlags, 1);                    /* amp_enabled_flag */
    if (!V383_HEVC_DEBLOCKING_DISABLED(pp)) {
        pp->pps_beta_offset_div2 = (signed char)((int)rnd(c, 13) - 6);
        pp->pps_tc_offset_div2 = (signed char)((int)rnd(c, 13) - 6);
    }
    pp->log2_parallel_merge_level_minus2 = (unsigned char)rnd(c, pp->log2_min_luma_coding_block_size_minus3 + 2u +
                                                                    pp->log2_diff_max_min_luma_coding_block_size);
    if (pp->sps_max_dec_pic_buffering_minus1 < 15)
        pp->sps_max_dec_pic_buffering_minus1++;
    if (!V383_HEVC_SCALING_LIST_ENABLED(pp) || c->nrec % 3 == 2)
        return;                                 /* the stream's lists */
    /* Every list and DC coefficient DXVA has is coded (4:2:0). */
    l = &qm->ucScalingLists0[0][0];
    for (i = 0; i < sizeof(*qm); i++)
        l[i] = (uint8_t)(c->nrec % 3 ? 1 + rnd(c, 255) : (i & 1 ? 130 : 2));
}

/* Index of the reference with picture order count poc, or -1. */
static int find_poc(const V383_DXVA_PicParams_HEVC *pp, int poc)
{
    unsigned i;

    for (i = 0; i < 15; i++)
        if (pp->RefPicList[i].bPicEntry != 0xFF && pp->PicOrderCntValList[i] == poc)
            return (int)i;
    return -1;
}

/* The picture parameters with what may differ taken out: the SPS's sets
 * (the rebuilt SPS has none), and the parser's surfaces (the rebuilt
 * stream outputs every picture at once, so its parser frees surfaces
 * sooner). The references are compared by picture order count. */
static void strip(V383_DXVA_PicParams_HEVC *pp)
{
    pp->num_short_term_ref_pic_sets = 0;
    pp->num_long_term_ref_pics_sps = 0;
    pp->ucNumDeltaPocsOfRefRpsIdx = 0;
    pp->wNumBitsForShortTermRPSInSlice = 0;
    pp->wFormatAndSequenceInfoFlags &= (unsigned short)~(1u << 13);     /* NoPicReorderingFlag */
    pp->CurrPic.bPicEntry = 0;
    memset(pp->RefPicList, 0, sizeof(pp->RefPicList));
    memset(pp->PicOrderCntValList, 0, sizeof(pp->PicOrderCntValList));
    memset(pp->RefPicSetStCurrBefore, 0, sizeof(pp->RefPicSetStCurrBefore));
    memset(pp->RefPicSetStCurrAfter, 0, sizeof(pp->RefPicSetStCurrAfter));
    memset(pp->RefPicSetLtCurr, 0, sizeof(pp->RefPicSetLtCurr));
}

static int same_refs(const V383_DXVA_PicParams_HEVC *a, const V383_DXVA_PicParams_HEVC *b)
{
    const unsigned char *la[3] = { a->RefPicSetStCurrBefore, a->RefPicSetStCurrAfter, a->RefPicSetLtCurr };
    const unsigned char *lb[3] = { b->RefPicSetStCurrBefore, b->RefPicSetStCurrAfter, b->RefPicSetLtCurr };
    unsigned i, k, na = 0, nb = 0;

    for (i = 0; i < 15; i++) {
        int j;

        if (a->RefPicList[i].bPicEntry == 0xFF)
            continue;
        na++;
        j = find_poc(b, a->PicOrderCntValList[i]);
        if (j < 0 || (a->RefPicList[i].bPicEntry & 0x80) != (b->RefPicList[j].bPicEntry & 0x80))
            return 0;
    }
    for (i = 0; i < 15; i++)
        nb += b->RefPicList[i].bPicEntry != 0xFF;
    if (na != nb)
        return 0;
    for (k = 0; k < 3; k++)
        for (i = 0; i < 8; i++) {
            if ((la[k][i] == 0xFF) != (lb[k][i] == 0xFF))
                return 0;
            if (la[k][i] != 0xFF && a->PicOrderCntValList[la[k][i]] != b->PicOrderCntValList[lb[k][i]])
                return 0;
        }
    return 1;
}

static int rebuild(void *ctx, const HevcPicture *pic)
{
    HCtx *c = ctx;
    HRec *r;
    V383_DXVA_PicParams_HEVC pp = pic->pp;
    V383_DXVA_Qmatrix_HEVC qm = pic->qm;
    MtkHevcPs before, tmp;
    MtkVdecAu au;
    unsigned vw = 0, vh = 0, n = 0;
    size_t cap = 2 * pic->stream_len + 4096 * pic->num_slices + 2 * MTK_HEVC_PPS_BYTES, o;
    uint8_t *buf;
    int k, sets;

    if (!pic->crop_left && !pic->crop_top) {
        vw = pic->width - pic->crop_right;
        vh = pic->height - pic->crop_bottom;
    }
    if (c->perturb)
        perturb(c, &pp, &qm);
    buf = malloc(cap);
    if (!buf)
        exit(2);
    /* Buffers too small for the sets, then for the first slice: refused,
     * and the state is as before. */
    before = c->v.hevc;
    k = mtk_vdec_hevc_au(&c->v, &pp, &qm, vw, vh, pic->stream, pic->stream_len, buf, 0, &au);
    if (k != MTK_VDEC_E_SPACE || memcmp(&before, &c->v.hevc, sizeof(before))) {
        fprintf(stderr, "picture %zu: no room not refused cleanly (%d)\n", c->nrec, k);
        c->failed = 1;
    }
    tmp = before;
    k = mtk_hevc_ps_build(&tmp, &pp, &qm, vw, vh);
    o = k < 0 ? 0 : ((k & MTK_HEVC_PS_SEND_VPS) ? tmp.vps_len : 0) + ((k & MTK_HEVC_PS_SEND_SPS) ? tmp.sps_len : 0) +
                    ((k & MTK_HEVC_PS_SEND_PPS) ? tmp.pps_len : 0);
    k = mtk_vdec_hevc_au(&c->v, &pp, &qm, vw, vh, pic->stream, pic->stream_len, buf, o + 4, &au);
    if (k != MTK_VDEC_E_SPACE || memcmp(&before, &c->v.hevc, sizeof(before))) {
        fprintf(stderr, "picture %zu: no room for a slice not refused cleanly (%d)\n", c->nrec, k);
        c->failed = 1;
    }
    k = mtk_vdec_hevc_au(&c->v, &pp, &qm, vw, vh, pic->stream, pic->stream_len, buf, cap, &au);
    if (k < 0) {
        fprintf(stderr, "picture %zu: refused (%d)\n", c->nrec, k);
        c->failed = 1;
        free(buf);
        return -1;
    }
    sets = au.sets;
    o = ((sets & MTK_HEVC_PS_SEND_VPS) ? c->v.hevc.vps_len : 0) +
        ((sets & MTK_HEVC_PS_SEND_SPS) ? c->v.hevc.sps_len : 0) + ((sets & MTK_HEVC_PS_SEND_PPS) ? c->v.hevc.pps_len : 0);
    if (au.surface != V383_PIC_INDEX(pic->pp.CurrPic) || au.refs != mtk_vdec_hevc_refs(&pic->pp) || au.len <= o ||
        (sets && sets != MTK_HEVC_PS_SEND_PPS && sets != 7) || (!c->nrec && sets != 7)) {
        fprintf(stderr, "picture %zu: the access unit is wrong (sets %d)\n", c->nrec, sets);
        c->failed = 1;
    }
    /* The slices, each 00 00 01 and a slice segment NAL unit. */
    while (o + 5 < au.len) {
        size_t e = o + 3;

        if (buf[o] || buf[o + 1] || buf[o + 2] != 1 || ((buf[o + 3] >> 1) & 0x3F) > 21)
            break;
        while (e + 3 <= au.len && !(buf[e] == 0 && buf[e + 1] == 0 && buf[e + 2] == 1))
            e++;
        if (e + 3 > au.len)
            e = au.len;
        if (!escaped_ok(buf + o + 3, 2, e - o - 3)) {
            fprintf(stderr, "picture %zu: a slice not escaped\n", c->nrec);
            c->failed = 1;
        }
        n++;
        o = e;
    }
    if (o != au.len || n != pic->num_slices) {
        fprintf(stderr, "picture %zu: %u slices of %u in the access unit\n", c->nrec, n, pic->num_slices);
        c->failed = 1;
    }
    if (mtk_hevc_ps_build(&c->v.hevc, &pp, &qm, vw, vh) != 0) {
        fprintf(stderr, "picture %zu: the same sets built twice differ\n", c->nrec);
        c->failed = 1;
    }
    if (!SETS_OK(&c->v.hevc)) {
        fprintf(stderr, "picture %zu: a set not escaped\n", c->nrec);
        c->failed = 1;
    }
    c->sps_sent += (sets & MTK_HEVC_PS_SEND_SPS) != 0;
    c->pps_sent += (sets & MTK_HEVC_PS_SEND_PPS) != 0;
    buf_add(&c->out, buf, au.len);
    plan_picture(&c->plan, &au, buf);
    free(buf);

    if (c->nrec == c->cap) {
        c->cap = c->cap ? 2 * c->cap : 64;
        c->rec = realloc(c->rec, c->cap * sizeof(*c->rec));
        if (!c->rec)
            exit(2);
    }
    r = &c->rec[c->nrec++];
    r->pp = pp;
    r->qm = qm;
    r->slices = pic->num_slices;
    r->crop[0] = pic->crop_left;
    r->crop[1] = pic->crop_right;
    r->crop[2] = pic->crop_top;
    r->crop[3] = pic->crop_bottom;
    return 0;
}

static int compare(void *ctx, const HevcPicture *pic)
{
    HCtx *c = ctx;
    const HRec *r;
    V383_DXVA_PicParams_HEVC a, b;
    size_t i = c->checked++, pos = 0, len = pic->stream_len;
    uint8_t *again;
    size_t n = 0;

    if (i >= c->nrec) {
        fprintf(stderr, "picture %zu: not in the original stream\n", i);
        c->failed = 1;
        return -1;
    }
    r = &c->rec[i];
    a = r->pp;
    b = pic->pp;
    if (!same_refs(&a, &b)) {
        fprintf(stderr, "picture %zu: the references differ\n", i);
        c->failed = 1;
    }
    strip(&a);
    strip(&b);
    if (memcmp(&a, &b, sizeof(a))) {
        const uint8_t *x = (const uint8_t *)&a, *y = (const uint8_t *)&b;
        size_t o;

        for (o = 0; o < sizeof(a) && x[o] == y[o]; o++)
            ;
        fprintf(stderr, "picture %zu: DXVA_PicParams_HEVC differs at byte %zu (%02x, rebuilt %02x)\n", i, o, x[o],
                y[o]);
        c->failed = 1;
    }
    if (V383_HEVC_SCALING_LIST_ENABLED(&r->pp) && memcmp(&r->qm, &pic->qm, sizeof(r->qm))) {
        fprintf(stderr, "picture %zu: DXVA_Qmatrix_HEVC differs\n", i);
        c->failed = 1;
    }
    if (pic->num_slices != r->slices) {
        fprintf(stderr, "picture %zu: %u slices, rebuilt %u\n", i, r->slices, pic->num_slices);
        c->failed = 1;
    }
    if (!r->crop[0] && !r->crop[2] &&
        (pic->crop_left || pic->crop_top || pic->crop_right != r->crop[1] || pic->crop_bottom != r->crop[3])) {
        fprintf(stderr, "picture %zu: cropping %u,%u rebuilt %u,%u\n", i, r->crop[1], r->crop[3], pic->crop_right,
                pic->crop_bottom);
        c->failed = 1;
    }
    /* The rebuilt headers are what the rebuilt DXVA writes again. */
    again = malloc(2 * len + 64);
    if (!again)
        exit(2);
    while (pos + 3 <= len) {
        size_t s = pos + 3, e = s;
        long k;

        while (e + 3 <= len && !(pic->stream[e] == 0 && pic->stream[e + 1] == 0 && pic->stream[e + 2] == 1))
            e++;
        if (e + 3 > len)
            e = len;
        k = mtk_hevc_slice(&pic->pp, pic->stream + s, e - s, again + n, 2 * len + 64 - n);
        if (k < 0) {
            fprintf(stderr, "picture %zu: a rebuilt slice refused (%ld)\n", i, k);
            c->failed = 1;
            break;
        }
        n += (size_t)k;
        pos = e;
    }
    if (n != len || memcmp(again, pic->stream, len)) {
        fprintf(stderr, "picture %zu: the rebuilt slice headers are not written the same again\n", i);
        c->failed = 1;
    }
    free(again);
    return 0;
}

/* ---- slice headers with long-term pictures */

typedef struct Bw {
    uint8_t b[256];
    unsigned bit;
} Bw;

static void bw(Bw *w, unsigned n, uint32_t v)
{
    while (n--) {
        if ((v >> n) & 1)
            w->b[w->bit >> 3] |= (uint8_t)(0x80u >> (w->bit & 7));
        w->bit++;
    }
}

static void bw_ue(Bw *w, uint32_t v)
{
    unsigned len = 0;

    while (((uint64_t)v + 1) >> (len + 1))
        len++;
    bw(w, len, 0);
    bw(w, len + 1, v + 1);
}

typedef struct Br {
    uint8_t b[512];
    size_t at[512];             /* where each byte is in the escaped payload */
    size_t n, bit;
} Br;

/* The RBSP of an escaped payload. */
static void br_init(Br *r, const uint8_t *p, size_t len)
{
    size_t i, z = 0;

    memset(r, 0, sizeof(*r));
    for (i = 0; i < len && r->n < sizeof(r->b); i++) {
        if (z >= 2 && p[i] == 3) {
            z = 0;
            continue;
        }
        r->at[r->n] = i;
        r->b[r->n++] = p[i];
        z = p[i] ? 0 : z + 1;
    }
}

static uint32_t br(Br *r, unsigned n)
{
    uint32_t v = 0;

    while (n--) {
        v = (v << 1) | ((r->b[r->bit >> 3] >> (7 - (r->bit & 7))) & 1);
        r->bit++;
    }
    return v;
}

static uint32_t br_ue(Br *r)
{
    unsigned lz = 0;

    while (!br(r, 1) && lz < 32)
        lz++;
    return (uint32_t)((1ull << lz) - 1 + br(r, lz));
}

/* A P slice of one picture with what pp says, as a stream would code it:
 * the set given, two long-term pictures from the SPS (lt_idx_sps) and one
 * of its own; then data bytes with an escape in them. */
static size_t lt_slice(const V383_DXVA_PicParams_HEVC *pp, uint8_t *nal, uint32_t lsb)
{
    static const uint8_t data[] = { 0xAB, 0x00, 0x00, 0x03, 0x01, 0xCD };
    unsigned bits = V383_HEVC_LOG2_MAX_POC_LSB_MINUS4(pp) + 4;
    Bw w;
    size_t n = 2, i, z = 0;

    memset(&w, 0, sizeof(w));
    bw(&w, 1, 1);               /* first_slice_segment_in_pic_flag */
    bw_ue(&w, 5);               /* slice_pic_parameter_set_id */
    bw_ue(&w, 1);               /* slice_type P */
    bw(&w, bits, lsb);
    bw(&w, 1, 0);               /* an explicit set, predicted from SPS set 1 */
    bw(&w, 1, 1);               /* inter_ref_pic_set_prediction_flag */
    bw_ue(&w, 0);               /* delta_idx_minus1 */
    bw(&w, 1, 1);               /* delta_rps_sign */
    bw_ue(&w, 5);               /* abs_delta_rps_minus1 */
    for (i = 0; i <= pp->ucNumDeltaPocsOfRefRpsIdx; i++) {
        bw(&w, 1, i == 0);      /* used_by_curr_pic_flag */
        if (i)
            bw(&w, 1, 0);       /* use_delta_flag */
    }
    bw_ue(&w, 2);               /* num_long_term_sps */
    bw_ue(&w, 1);               /* num_long_term_pics */
    bw(&w, 1, 0);               /* lt_idx_sps[0] (two in the SPS: one bit) */
    bw(&w, 1, 1);               /* delta_poc_msb_present_flag[0] */
    bw_ue(&w, 3);               /* delta_poc_msb_cycle_lt[0] */
    bw(&w, 1, 1);               /* lt_idx_sps[1] */
    bw(&w, 1, 0);               /* delta_poc_msb_present_flag[1] */
    bw(&w, bits, 7);            /* poc_lsb_lt[2] */
    bw(&w, 1, 0);               /* used_by_curr_pic_lt_flag[2] */
    bw(&w, 1, 0);               /* delta_poc_msb_present_flag[2] */
    bw(&w, 1, 0);               /* num_ref_idx_active_override_flag */
    bw_ue(&w, 0);               /* five_minus_max_num_merge_cand */
    bw_ue(&w, 0);               /* slice_qp_delta */
    bw(&w, 1, 1);               /* byte_alignment */
    while (w.bit & 7)
        bw(&w, 1, 0);
    nal[0] = 1 << 1;            /* TRAIL_R */
    nal[1] = 1;
    for (i = 0; i < w.bit / 8; i++) {
        if (z >= 2 && w.b[i] <= 3) {
            nal[n++] = 3;
            z = 0;
        }
        nal[n++] = w.b[i];
        z = w.b[i] ? 0 : z + 1;
    }
    memcpy(nal + n, data, sizeof(data));
    return n + sizeof(data);
}

/* What the decoder derives from a rewritten header (8.3.2): the short-term
 * and long-term pictures and whether each is used, by picture order count.
 * Returns how many, or -1. */
static int lt_read(const V383_DXVA_PicParams_HEVC *pp, const uint8_t *out, size_t len, int *poc, int *used,
                   int *lt, size_t *data)
{
    unsigned bits = V383_HEVC_LOG2_MAX_POC_LSB_MINUS4(pp) + 4, i, nn, np, nl;
    uint32_t max = 1u << bits, lsb;
    int cur = pp->CurrPicOrderCntVal, d = 0, n = 0, cycle = 0;
    Br r;

    if (len < 6 || out[0] || out[1] || out[2] != 1 || out[3] != 2 || out[4] != 1)
        return -1;
    br_init(&r, out + 5, len - 5);
    if (br(&r, 1) != 1 || br_ue(&r) != 0 || br_ue(&r) != 1)
        return -1;
    lsb = br(&r, bits);
    if (lsb != ((uint32_t)cur & (max - 1)) || br(&r, 1) != 0)
        return -1;
    nn = br_ue(&r);
    np = br_ue(&r);
    for (i = 0; i < nn; i++) {
        d -= (int)br_ue(&r) + 1;
        poc[n] = cur + d;
        used[n] = (int)br(&r, 1);
        lt[n++] = 0;
    }
    for (i = 0, d = 0; i < np; i++) {
        d += (int)br_ue(&r) + 1;
        poc[n] = cur + d;
        used[n] = (int)br(&r, 1);
        lt[n++] = 0;
    }
    nl = br_ue(&r);
    for (i = 0; i < nl; i++) {
        uint32_t l = br(&r, bits);

        used[n] = (int)br(&r, 1);
        lt[n] = 1;
        if (br(&r, 1)) {
            cycle += (int)br_ue(&r);
            poc[n] = (int)l + cur - cycle * (int)max - (int)((uint32_t)cur & (max - 1));
        } else {
            unsigned k;

            poc[n] = 0x7FFFFFFF;    /* found by its LSBs among the references */
            for (k = 0; k < 15; k++)
                if (pp->RefPicList[k].bPicEntry != 0xFF && ((uint32_t)pp->PicOrderCntValList[k] & (max - 1)) == l)
                    poc[n] = pp->PicOrderCntValList[k];
        }
        n++;
    }
    if (br(&r, 1) != 0)         /* num_ref_idx_active_override_flag */
        return -1;
    (void)br_ue(&r);            /* five_minus_max_num_merge_cand */
    (void)br_ue(&r);            /* slice_qp_delta */
    if (br(&r, 1) != 1)
        return -1;
    while (r.bit & 7)
        if (br(&r, 1))
            return -1;
    *data = 5 + r.at[r.bit / 8 - 1] + 1;
    return n;
}

/* One slice of pp\x27s picture whose slice_pic_order_cnt_lsb is the
 * picture\x27s plus lsb_off: written again, then read back. want: the
 * refusal expected, 0 for none. */
static int lt_case(V383_DXVA_PicParams_HEVC *pp, int lsb_off, int want, const char *what)
{
    uint8_t nal[300], out[600];
    int poc[40], used[40], lt[40], n, i, j, bad = 0;
    size_t len = lt_slice(pp, nal, ((uint32_t)pp->CurrPicOrderCntVal + (uint32_t)lsb_off) & 15), data = 0;
    long k = mtk_hevc_slice(pp, nal, len, out, sizeof(out));

    if (want) {
        if (k != want) {
            fprintf(stderr, "long-term %s: %ld, not refused (%d)\n", what, k, want);
            return 1;
        }
        return 0;
    }
    if (k < 0) {
        fprintf(stderr, "long-term %s: refused (%ld)\n", what, k);
        return 1;
    }
    n = lt_read(pp, out, (size_t)k, poc, used, lt, &data);
    if (n < 0 || (size_t)k - data != 6 || memcmp(out + data, nal + len - 6, 6) || !escaped_ok(out + 3, 2, (size_t)k - 3)) {
        fprintf(stderr, "long-term %s: the header does not read back, or the data moved\n", what);
        return 1;
    }
    /* Every reference once, of its kind, used as the lists say; the used
     * long-term ones in RefPicSetLtCurr\x27s order. */
    for (i = 0, j = 0; i < n; i++) {
        int x = find_poc(pp, poc[i]), u = 0;
        unsigned m;

        if (x < 0 || (pp->RefPicList[x].bPicEntry >> 7) != lt[i]) {
            bad = 1;
            continue;
        }
        for (m = 0; m < 8; m++)
            u |= pp->RefPicSetStCurrBefore[m] == x || pp->RefPicSetStCurrAfter[m] == x || pp->RefPicSetLtCurr[m] == x;
        if (u != used[i])
            bad = 1;
        if (lt[i] && used[i] && pp->RefPicSetLtCurr[j++] != x)
            bad = 1;
    }
    for (i = 0; i < 15; i++)
        if (pp->RefPicList[i].bPicEntry != 0xFF) {
            int seen = 0;

            for (j = 0; j < n; j++)
                seen += poc[j] == pp->PicOrderCntValList[i];
            bad |= seen != 1;
        }
    if (bad)
        fprintf(stderr, "long-term %s: the rewritten header derives other references\n", what);
    return bad;
}

static void ref(V383_DXVA_PicParams_HEVC *pp, unsigned i, unsigned slot, int lt, int poc)
{
    pp->RefPicList[i].bPicEntry = (unsigned char)(slot | (lt ? 0x80 : 0));
    pp->PicOrderCntValList[i] = poc;
}

static int long_term(void)
{
    V383_DXVA_PicParams_HEVC pp;
    int bad = 0;

    memset(&pp, 0, sizeof(pp));
    pp.wFormatAndSequenceInfoFlags = 1;                 /* 4:2:0, 8 bits, 4 POC LSB bits */
    pp.PicWidthInMinCbsY = 22;
    pp.PicHeightInMinCbsY = 18;
    pp.log2_diff_max_min_luma_coding_block_size = 1;    /* 8x8 to 16x16 */
    pp.log2_diff_max_min_transform_block_size = 2;
    pp.sps_max_dec_pic_buffering_minus1 = 6;
    pp.num_short_term_ref_pic_sets = 2;
    pp.num_long_term_ref_pics_sps = 2;
    pp.ucNumDeltaPocsOfRefRpsIdx = 2;
    pp.dwCodingParamToolFlags = 1u << 17;               /* long_term_ref_pics_present_flag */
    pp.CurrPicOrderCntVal = 66;                         /* LSBs 2, MSBs 64 */
    memset(pp.RefPicList, 0xFF, sizeof(pp.RefPicList));
    memset(pp.RefPicSetStCurrBefore, 0xFF, 8);
    memset(pp.RefPicSetStCurrAfter, 0xFF, 8);
    memset(pp.RefPicSetLtCurr, 0xFF, 8);

    /* A used short-term picture, a kept one before it and one after the
     * picture; a used long-term picture four MSB cycles back and a kept one
     * two back. */
    ref(&pp, 0, 1, 1, 3);
    ref(&pp, 1, 2, 1, 40);
    ref(&pp, 2, 3, 0, 60);
    ref(&pp, 3, 4, 0, 70);
    ref(&pp, 4, 5, 0, 57);
    pp.RefPicSetStCurrBefore[0] = 2;
    pp.RefPicSetLtCurr[0] = 0;
    bad |= lt_case(&pp, 0, 0, "cycles 4 and 2");
    /* Both used, the farther first: the cycles would go down, so the
     * second is found by its LSBs, which no other picture has. */
    ref(&pp, 1, 2, 1, 53);
    pp.RefPicSetLtCurr[1] = 1;
    bad |= lt_case(&pp, 0, 0, "found by LSBs");
    /* LSBs another reference has (37 and 53 both end in 5): not coded. */
    ref(&pp, 0, 1, 1, 37);
    bad |= lt_case(&pp, 0, MTK_HEVC_E_REFS, "LSBs not alone");
    /* A long-term picture at a later MSB cycle than the picture. */
    ref(&pp, 0, 1, 1, 90);
    ref(&pp, 1, 2, 1, 40);
    pp.RefPicSetLtCurr[1] = 0xFF;
    bad |= lt_case(&pp, 0, 0, "later cycle");
    /* A list naming a short-term picture as long-term, a picture twice. */
    pp.RefPicSetLtCurr[0] = 2;
    bad |= lt_case(&pp, 0, MTK_HEVC_E_REFS, "short-term in LtCurr");
    pp.RefPicSetLtCurr[0] = 0;
    pp.RefPicSetStCurrBefore[1] = 2;
    bad |= lt_case(&pp, 0, MTK_HEVC_E_REFS, "twice in a list");
    pp.RefPicSetStCurrBefore[1] = 0xFF;
    /* More references than the DPB holds. */
    pp.sps_max_dec_pic_buffering_minus1 = 3;
    bad |= lt_case(&pp, 0, MTK_HEVC_E_REFS, "more than the DPB");
    pp.sps_max_dec_pic_buffering_minus1 = 6;
    /* DXVA\x27s picture order count is not the slice\x27s LSBs. */
    bad |= lt_case(&pp, 1, MTK_HEVC_E_REFS, "other LSBs");
    bad |= lt_case(&pp, 0, 0, "the same again");
    return bad;
}

/* ---- without a stream */

static void base(V383_DXVA_PicParams_HEVC *pp)
{
    memset(pp, 0, sizeof(*pp));
    pp->wFormatAndSequenceInfoFlags = 1 | (12u << 9);   /* 4:2:0, 16 POC LSB bits */
    pp->log2_diff_max_min_luma_coding_block_size = 3;   /* 8x8 to 64x64 */
    pp->log2_diff_max_min_transform_block_size = 3;
    pp->max_transform_hierarchy_depth_inter = 4;
    pp->max_transform_hierarchy_depth_intra = 4;
    pp->sps_max_dec_pic_buffering_minus1 = 15;
    pp->num_ref_idx_l0_default_active_minus1 = 14;
    pp->num_ref_idx_l1_default_active_minus1 = 14;
    pp->init_qp_minus26 = -26;
    pp->pps_cb_qp_offset = -12;
    pp->pps_cr_qp_offset = 12;
}

static int hevc_refusals(void)
{
    V383_DXVA_PicParams_HEVC pp;
    MtkHevcPs st, before;
    int bad = 0;

    mtk_hevc_ps_init(&st);
    base(&pp);
    pp.PicWidthInMinCbsY = 240;
    pp.PicHeightInMinCbsY = 135;
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != 7;
    before = st;
    pp.wFormatAndSequenceInfoFlags = 2;                 /* 4:2:2 */
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != MTK_HEVC_E_PROFILE;
    pp.wFormatAndSequenceInfoFlags = 1 | (3u << 3);     /* 11-bit luma */
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != MTK_HEVC_E_PROFILE;
    pp.wFormatAndSequenceInfoFlags = 1 | (2u << 3) | (2u << 6);        /* Main 10 */
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != 7;
    st = before;
    base(&pp);
    pp.PicWidthInMinCbsY = 240;
    pp.PicHeightInMinCbsY = 135;
    pp.log2_diff_max_min_luma_coding_block_size = 4;    /* 128x128 */
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != MTK_HEVC_E_PARAM;
    base(&pp);
    pp.PicWidthInMinCbsY = 240;
    pp.PicHeightInMinCbsY = 135;
    pp.init_qp_minus26 = -27;
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != MTK_HEVC_E_PARAM;
    pp.init_qp_minus26 = 0;
    pp.dwCodingSettingPicturePropertyFlags = 1u << 7;   /* tiles: 21 columns */
    pp.num_tile_columns_minus1 = 20;
    bad |= mtk_hevc_ps_build(&st, &pp, NULL, 0, 0) != MTK_HEVC_E_PARAM;
    if (memcmp(&st, &before, sizeof(st)))
        bad = 1;
    if (bad)
        fprintf(stderr, "hevc refusals: wrong result\n");
    return bad;
}

/* Every picture size the levels allow, then the longest scaling lists
 * at a few: the sets are escaped, whatever their bits. */
static int hevc_sizes(void)
{
    V383_DXVA_PicParams_HEVC pp;
    V383_DXVA_Qmatrix_HEVC qm;
    MtkHevcPs st;
    unsigned w, h, i, bad = 0, n = 0;

    base(&pp);
    pp.dwCodingSettingPicturePropertyFlags = (1u << 2) | (1u << 10);   /* cu_qp_delta, tiles\x27 loop filter */
    pp.diff_cu_qp_delta_depth = 3;
    mtk_hevc_ps_init(&st);
    for (w = 1; w <= 2048; w++)
        for (h = 1; h <= 2048; h += 1 + (h > 64) * 31) {
            pp.PicWidthInMinCbsY = (unsigned short)w;
            pp.PicHeightInMinCbsY = (unsigned short)h;
            /* Two tile columns and rows when there are CTBs for them. */
            pp.num_tile_columns_minus1 = (unsigned char)(w > 16);
            pp.num_tile_rows_minus1 = (unsigned char)(h > 16);
            pp.dwCodingSettingPicturePropertyFlags &= ~(1u << 7);
            if (w > 16 || h > 16)
                pp.dwCodingSettingPicturePropertyFlags |= 1u << 7;
            if (mtk_hevc_ps_build(&st, &pp, NULL, 8 * w - (w & 7), 8 * h - (h & 7)) < 0 ||
                !SETS_OK(&st))
                bad++;
            n++;
        }
    pp.dwCodingParamToolFlags = 1;                      /* scaling_list_enabled_flag */
    for (w = 0; w < 64; w++) {
        pp.PicWidthInMinCbsY = (unsigned short)(240 + w);
        pp.PicHeightInMinCbsY = 135;
        /* Deltas of -128 (the longest code), and of every other size. */
        for (i = 0; i < sizeof(qm); i++)
            ((uint8_t *)&qm)[i] = (uint8_t)(w & 1 ? (i & 1 ? 129 : 1) : 1 + (i * (w + 1) * 37) % 255);
        if (mtk_hevc_ps_build(&st, &pp, &qm, 0, 0) < 0 || !SETS_OK(&st) ||
            st.pps_len < (w & 1 ? 1900u : 200u))
            bad++;
        n++;
    }
    if (bad)
        fprintf(stderr, "hevc sizes: %u of %u sets refused, short or not escaped\n", bad, n);
    return bad != 0;
}

/* ---- random sets, read back */

static uint32_t fz(uint32_t *seed, uint32_t n)
{
    *seed = *seed * 1664525u + 1013904223u;
    return (*seed >> 8) % n;
}

static unsigned umin(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

/* Random DXVA values of an IDR picture, each within what Main and Main 10
 * allow, with the values the sets do not carry (8.3.2, 7.4.3) as the
 * parser infers them. */
static void random_pp(uint32_t *sd, V383_DXVA_PicParams_HEVC *pp, V383_DXVA_Qmatrix_HEVC *qm)
{
    unsigned bdl = fz(sd, 3), bdc = fz(sd, 3), ctb = 4 + fz(sd, 3), min_cb = 3 + fz(sd, ctb - 2), mtb, tbd;
    unsigned w, h, cx, cy, i, t = 0, st = (1u << 16) | (1u << 17) | (1u << 18), cols = 1, rows = 1;

    if (min_cb > ctb)
        min_cb = ctb;
    mtb = 2 + fz(sd, umin(min_cb - 1, umin(ctb, 5)) - 1);
    tbd = fz(sd, umin(ctb, 5) - mtb + 1);
    memset(pp, 0, sizeof(*pp));
    pp->wFormatAndSequenceInfoFlags = (unsigned short)(1 | (bdl << 3) | (bdc << 6) | (fz(sd, 13) << 9));
    pp->log2_min_luma_coding_block_size_minus3 = (unsigned char)(min_cb - 3);
    pp->log2_diff_max_min_luma_coding_block_size = (unsigned char)(ctb - min_cb);
    pp->log2_min_transform_block_size_minus2 = (unsigned char)(mtb - 2);
    pp->log2_diff_max_min_transform_block_size = (unsigned char)tbd;
    pp->max_transform_hierarchy_depth_inter = (unsigned char)fz(sd, ctb - mtb + 1);
    pp->max_transform_hierarchy_depth_intra = (unsigned char)fz(sd, ctb - mtb + 1);
    w = 1 + fz(sd, 4096 >> min_cb);
    h = 1 + fz(sd, 2304 >> min_cb);
    pp->PicWidthInMinCbsY = (unsigned short)w;
    pp->PicHeightInMinCbsY = (unsigned short)h;
    cx = ((w << min_cb) + (1u << ctb) - 1) >> ctb;
    cy = ((h << min_cb) + (1u << ctb) - 1) >> ctb;
    pp->sps_max_dec_pic_buffering_minus1 = (unsigned char)fz(sd, 16);
    pp->num_ref_idx_l0_default_active_minus1 = (unsigned char)fz(sd, 15);
    pp->num_ref_idx_l1_default_active_minus1 = (unsigned char)fz(sd, 15);
    pp->init_qp_minus26 = (signed char)((int)fz(sd, 52 + 6 * bdl) - 26 - 6 * (int)bdl);
    pp->pps_cb_qp_offset = (signed char)((int)fz(sd, 25) - 12);
    pp->pps_cr_qp_offset = (signed char)((int)fz(sd, 25) - 12);
    pp->log2_parallel_merge_level_minus2 = (unsigned char)fz(sd, ctb - 1);

    t |= fz(sd, 2) | (fz(sd, 2) << 1) | (fz(sd, 2) << 2);      /* scaling lists, AMP, SAO */
    if (fz(sd, 2)) {                                            /* PCM (7.4.3.2.1) */
        unsigned lo = umin(min_cb, 5), hi = umin(ctb, 5), m = lo + fz(sd, hi - lo + 1);

        t |= (1u << 3) | (fz(sd, 8 + bdl) << 4) | (fz(sd, 8 + bdc) << 8) | ((m - 3) << 12) |
             (fz(sd, hi - m + 1) << 14) | (fz(sd, 2) << 16);
    }
    for (i = 17; i <= 21; i++)          /* long-term, TMVP, strong intra, dependent slices, output flag */
        t |= fz(sd, 2) << i;
    t |= (fz(sd, 8) << 22) | (fz(sd, 2) << 25) | (fz(sd, 2) << 26);
    pp->dwCodingParamToolFlags = t;

    for (i = 0; i <= 6; i++)            /* constrained intra to transquant bypass */
        st |= fz(sd, 2) << i;
    if (st & (1u << 2))
        pp->diff_cu_qp_delta_depth = (unsigned char)fz(sd, ctb - min_cb + 1);
    if (cx * cy > 1 && fz(sd, 2)) {
        cols = 1 + fz(sd, umin(20, cx));
        rows = 1 + fz(sd, umin(22, cy));
    }
    if (cols * rows > 1) {
        st |= (1u << 7) | (fz(sd, 2) << 10);
        pp->num_tile_columns_minus1 = (unsigned char)(cols - 1);
        pp->num_tile_rows_minus1 = (unsigned char)(rows - 1);
        if (fz(sd, 2)) {
            st |= 1u << 9;
        } else {
            unsigned left = cx - cols;          /* beyond one CTB each */

            for (i = 0; i + 1 < cols; i++) {
                unsigned e = fz(sd, left / 2 + 1);

                pp->column_width_minus1[i] = (unsigned short)e;
                left -= e;
            }
            left = cy - rows;
            for (i = 0; i + 1 < rows; i++) {
                unsigned e = fz(sd, left / 2 + 1);

                pp->row_height_minus1[i] = (unsigned short)e;
                left -= e;
            }
        }
    } else {
        st |= 1u << 10;                 /* loop_filter_across_tiles_enabled_flag inferred */
    }
    st |= (fz(sd, 2) << 8) | (fz(sd, 2) << 11) | (fz(sd, 2) << 12) | (fz(sd, 2) << 13) | (fz(sd, 2) << 14) |
          (fz(sd, 2) << 15);
    if (!(st & (1u << 13)) && fz(sd, 2)) {
        pp->pps_beta_offset_div2 = (signed char)((int)fz(sd, 13) - 6);
        pp->pps_tc_offset_div2 = (signed char)((int)fz(sd, 13) - 6);
    }
    pp->dwCodingSettingPicturePropertyFlags = st;

    memset(pp->RefPicList, 0xFF, sizeof(pp->RefPicList));
    memset(pp->RefPicSetStCurrBefore, 0xFF, sizeof(pp->RefPicSetStCurrBefore));
    memset(pp->RefPicSetStCurrAfter, 0xFF, sizeof(pp->RefPicSetStCurrAfter));
    memset(pp->RefPicSetLtCurr, 0xFF, sizeof(pp->RefPicSetLtCurr));
    pp->StatusReportFeedbackNumber = 1;
    for (i = 0; i < sizeof(*qm); i++)
        ((uint8_t *)qm)[i] = (uint8_t)(1 + fz(sd, 255));
}

static size_t escape(uint8_t *out, const uint8_t *in, size_t n)
{
    size_t i, o = 0, z = 0;

    for (i = 0; i < n; i++) {
        if (z >= 2 && in[i] <= 3) {
            out[o++] = 3;
            z = 0;
        }
        out[o++] = in[i];
        z = in[i] ? 0 : z + 1;
    }
    return o;
}

/* An IDR_W_RADL slice of the picture pp describes, as a stream with these
 * sets would code it (7.3.6.1), after 00 00 01; then slice data bytes. */
static size_t idr_slice(const V383_DXVA_PicParams_HEVC *pp, uint8_t *out)
{
    static const uint8_t data[] = { 0xA5, 0x00, 0x00, 0x01, 0x5A, 0x80 };
    unsigned sao = V383_HEVC_SAO_ENABLED(pp);
    Bw w;
    size_t n;

    memset(&w, 0, sizeof(w));
    bw(&w, 1, 1);                       /* first_slice_segment_in_pic_flag */
    bw(&w, 1, 0);                       /* no_output_of_prior_pics_flag */
    bw_ue(&w, 0);                       /* slice_pic_parameter_set_id */
    bw(&w, V383_HEVC_NUM_EXTRA_SH_BITS(pp), 0);
    bw_ue(&w, 2);                       /* slice_type I */
    if (V383_HEVC_OUTPUT_FLAG_PRESENT(pp))
        bw(&w, 1, 1);
    if (sao)
        bw(&w, 2, 3);                   /* slice_sao_luma_flag, slice_sao_chroma_flag */
    bw_ue(&w, 0);                       /* slice_qp_delta */
    if (V383_HEVC_SLICE_CHROMA_QP_OFFSETS(pp))
        bw(&w, 2, 3);                   /* slice_cb_qp_offset, slice_cr_qp_offset: 0 */
    if (V383_HEVC_DEBLOCKING_OVERRIDE(pp))
        bw(&w, 1, 0);
    if (V383_HEVC_LF_ACROSS_SLICES(pp) && (sao || !V383_HEVC_DEBLOCKING_DISABLED(pp)))
        bw(&w, 1, 1);
    if (V383_HEVC_TILES_ENABLED(pp) || V383_HEVC_ENTROPY_CODING_SYNC(pp))
        bw_ue(&w, 0);                   /* num_entry_point_offsets */
    if (V383_HEVC_SH_EXTENSION_PRESENT(pp))
        bw_ue(&w, 0);
    bw(&w, 1, 1);                       /* byte_alignment */
    while (w.bit & 7)
        bw(&w, 1, 0);
    out[0] = 0;
    out[1] = 0;
    out[2] = 1;
    out[3] = 19 << 1;
    out[4] = 1;
    n = 5 + escape(out + 5, w.b, w.bit / 8);
    n += escape(out + n, data, sizeof(data));
    return n;
}

typedef struct Fuzz {
    const V383_DXVA_PicParams_HEVC *pp;
    const V383_DXVA_Qmatrix_HEVC *qm;
    unsigned crop, pictures, bad;
} Fuzz;

static int fuzz_cmp(void *ctx, const HevcPicture *pic)
{
    Fuzz *f = ctx;
    V383_DXVA_PicParams_HEVC a = *f->pp, b = pic->pp;
    unsigned no_tiles = (1u << 9) | (1u << 10);

    f->pictures++;
    strip(&a);
    strip(&b);
    if (!V383_HEVC_TILES_ENABLED(&a)) {
        a.dwCodingSettingPicturePropertyFlags &= ~no_tiles;
        b.dwCodingSettingPicturePropertyFlags &= ~no_tiles;
    }
    if (memcmp(&a, &b, sizeof(a)) ||
        (V383_HEVC_SCALING_LIST_ENABLED(f->pp) && f->qm && memcmp(f->qm, &pic->qm, sizeof(*f->qm))) ||
        pic->crop_left || pic->crop_top || pic->crop_right != f->crop || pic->crop_bottom != f->crop)
        f->bad++;
    return 0;
}

/* Random sets, each with an IDR slice, read back by the parser: the same
 * DXVA, whatever no test stream has (tiles, PCM, extra slice header bits,
 * output flags, header extensions). */
static int random_sets(void)
{
    static uint8_t au[MTK_HEVC_VPS_BYTES + MTK_HEVC_SPS_BYTES + MTK_HEVC_PPS_BYTES + 64];
    V383_DXVA_PicParams_HEVC pp;
    V383_DXVA_Qmatrix_HEVC qm;
    uint32_t seed = 7;
    unsigned i, refused = 0, wrong = 0, n = 3000;

    for (i = 0; i < n; i++) {
        MtkHevcPs st;
        HevcParser p;
        Fuzz f;
        unsigned wd, ht, k;
        size_t len = 0;
        int use_qm;

        random_pp(&seed, &pp, &qm);
        use_qm = fz(&seed, 4) != 0;     /* else the default lists */
        wd = (unsigned)pp.PicWidthInMinCbsY << (pp.log2_min_luma_coding_block_size_minus3 + 3);
        ht = (unsigned)pp.PicHeightInMinCbsY << (pp.log2_min_luma_coding_block_size_minus3 + 3);
        k = umin(fz(&seed, 4), umin(wd, ht) / 2 - 1);  /* cropping, 2 k samples right and below */
        mtk_hevc_ps_init(&st);
        if (mtk_hevc_ps_build(&st, &pp, use_qm ? &qm : NULL, wd - 2 * k, ht - 2 * k) != 7) {
            refused++;
            continue;
        }
        memcpy(au, st.vps, st.vps_len);
        len = st.vps_len;
        memcpy(au + len, st.sps, st.sps_len);
        len += st.sps_len;
        memcpy(au + len, st.pps, st.pps_len);
        len += st.pps_len;
        len += idr_slice(&pp, au + len);
        memset(&f, 0, sizeof(f));
        f.pp = &pp;
        f.qm = use_qm ? &qm : NULL;
        f.crop = 2 * k;
        hevc_init(&p, NULL, NULL);
        p.max_bit_depth_minus8 = 2;
        if (hevc_run(&p, au, len, 0, fuzz_cmp, &f) || f.pictures != 1 || f.bad) {
            if (!wrong)
                fprintf(stderr, "random sets %u: %s\n", i, p.err[0] ? p.err : "read back differently");
            wrong++;
        }
        hevc_free(&p);
    }
    if (refused || wrong)
        fprintf(stderr, "random sets: %u of %u refused, %u read back differently\n", refused, n, wrong);
    return refused || wrong;
}

int hevc_checks(void)
{
    return hevc_refusals() || hevc_sizes() || long_term() || random_sets();
}

int hevc_stream(const char *path, const uint8_t *d, size_t len, const char *out, const char *plan, int perturb_all)
{
    HevcParser p;
    HCtx c;
    int r = 0;

    memset(&c, 0, sizeof(c));
    c.perturb = perturb_all;
    c.seed = 1;
    mtk_vdec_init(&c.v);
    hevc_init(&p, NULL, NULL);
    p.max_bit_depth_minus8 = 2;
    if (hevc_run(&p, d, len, 0, rebuild, &c) || c.failed) {
        fprintf(stderr, "%s: %s\n", path, p.err[0] ? p.err : "rebuild failed");
        r = 1;
        goto done;
    }
    hevc_free(&p);
    hevc_init(&p, NULL, NULL);
    p.max_bit_depth_minus8 = 2;
    if (hevc_run(&p, c.out.d, c.out.len, 0, compare, &c) || c.failed || c.checked != c.nrec || !c.nrec) {
        fprintf(stderr, "%s: rebuilt stream: %s (%zu of %zu pictures)\n", path,
                p.err[0] ? p.err : c.nrec ? "differs" : "no pictures", c.checked, c.nrec);
        r = 1;
        goto done;
    }
    if ((out && write_file(out, c.out.d, c.out.len)) || (plan && write_plan(plan, c.nrec, &c.plan))) {
        r = 2;
        goto done;
    }
    printf("%s%s: %zu pictures, %u VPS and SPS and %u PPS sent, the same DXVA from the rebuilt sets and slice "
           "headers\n", path, c.perturb ? " (perturbed)" : "", c.nrec, c.sps_sent, c.pps_sent);
done:
    hevc_free(&p);
    free(c.rec);
    free(c.out.d);
    free(c.plan.d);
    return r;
}
