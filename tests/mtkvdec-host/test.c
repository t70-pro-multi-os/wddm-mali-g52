// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 backend's H.264 access units (video/mtk/mtk_vdec.c, the sets
 * from video/mtk/h264_ps.c) on the host. Every picture of a stream, as the
 * repository's H.264 parser turns it into DXVA (what the UMD is given),
 * has its SPS and PPS written again from the DXVA values alone; the slices
 * follow as they came. The stream so
 * rebuilt is then parsed again, and every picture must give the same DXVA
 * picture parameters, scaling lists and slices as the original: the stock
 * decoder, reading the rebuilt sets, decodes what the stream's own would
 * have it decode. `make run`; `make ffmpeg-check` also decodes both
 * streams with FFmpeg and compares the pictures. HEVC streams go to
 * hevc.c, which does the same for HEVC, and VP9 streams (IVF) to vp9.c,
 * which checks the frames the backend sends as they came.
 *
 * --perturb: before the sets are built, every picture's values that the
 * slice headers do not depend on are changed (chroma QP offsets, initial
 * QPs, constrained intra prediction, the scaling lists, and for the whole
 * stream the level's side of 3.1 and direct_8x8_inference_flag), so that
 * each is seen to reach the rebuilt sets; some pictures' scaling lists
 * force emulation prevention. The rebuilt stream is then only parsed, not
 * decoded.
 *
 * --plan FILE: what the backend sends the decoder for each picture, for
 * vcuhost --decode (vcodec/host/vdec_drive.c): "MTKVDEC1", u32 pictures,
 * then for each the DXVA surface it goes into, the surfaces its
 * references are in (bit s for surface s; frames the stream skipped,
 * which no surface holds, are left out), the access unit's length and
 * the access unit: the rebuilt sets when they changed, then the slices
 * (for VP9 the frame).
 *
 * Also, with no stream: refusals of the set builder, the backend's
 * tracking of the surfaces the decoder has, maliwddm's check of the
 * MT6789's decode escapes (video/mtk/mtk_vdec_kmd.h), hevc.c's checks
 * of the HEVC sets and slice headers, and vp9.c's of the VP9 frame
 * check.
 *
 *   mtkvdec-host [STREAM [--out FILE] [--plan FILE] [--perturb]]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../tools/windows/vdectest/h264parse.h"
#include "../../tools/windows/vdectest/hevcparse.h"
#include "../../tools/windows/vdectest/vp9parse.h"
#include "../../video/mtk/mtk_vdec.h"
#include "../../video/vdpu383/vdpu383_ioctl.h"
#include "../../video/vdec_kmd.h"
#include "../../video/mtk/mtk_vdec_kmd.h"
#include "common.h"

typedef struct Rec {
    V383_DXVA_PicParams_H264 pp;
    V383_DXVA_Qmatrix_H264 qm;
    uint8_t *stream;
    size_t stream_len;
    unsigned crop[4];
} Rec;

typedef struct Ctx {
    MtkVdec v;                  /* the backend's state (video/mtk/mtk_vdec.c) */
    Rec *rec;
    size_t nrec, cap;
    Buf out, plan;
    size_t checked;
    unsigned sps_sent, pps_sent;
    int perturb;
    uint32_t seed;
    int failed;
} Ctx;

static unsigned rnd(Ctx *c, unsigned n)
{
    c->seed = c->seed * 1664525u + 1013904223u;
    return (c->seed >> 8) % n;
}

/* Values the slice headers do not depend on (see --perturb). */
static void perturb(Ctx *c, V383_DXVA_PicParams_H264 *pp, V383_DXVA_Qmatrix_H264 *qm)
{
    size_t i = c->nrec;
    unsigned l, j;

    pp->chroma_qp_index_offset = (signed char)((int)rnd(c, 25) - 12);
    pp->second_chroma_qp_index_offset = (signed char)((int)rnd(c, 25) - 12);
    pp->pic_init_qp_minus26 = (signed char)((int)rnd(c, 52) - 26);
    pp->pic_init_qs_minus26 = (signed char)((int)rnd(c, 52) - 26);
    V383_PP_SET(pp, V383_PP_CONSTRAINED_INTRA_PRED, 1, rnd(c, 2));
    V383_PP_SET(pp, V383_PP_MIN_LUMA_BIPRED_8X8, 1, !V383_PP_GET(pp, V383_PP_MIN_LUMA_BIPRED_8X8, 1));
    if (V383_PP_GET(pp, V383_PP_FRAME_MBS_ONLY, 1))
        pp->direct_8x8_inference_flag = (unsigned char)!pp->direct_8x8_inference_flag;
    if (i % 3 == 2)
        return;                                 /* the stream's lists */
    for (l = 0; l < 6; l++)
        for (j = 0; j < 16; j++)
            qm->bScalingLists4x4[l][j] = (uint8_t)(i % 3 ? 1 + rnd(c, 255) : (j & 1 ? 130 : 2));
    /* The 8x8 lists are sent only with the 8x8 transform. */
    if (V383_PP_GET(pp, V383_PP_TRANSFORM_8X8, 1))
        for (l = 0; l < 2; l++)
            for (j = 0; j < 64; j++)
                qm->bScalingLists8x8[l][j] = (uint8_t)(i % 3 ? 1 + rnd(c, 255) : (j & 1 ? 2 : 130));
}

void buf_add(Buf *b, const void *d, size_t n)
{
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2;
        b->d = realloc(b->d, b->cap);
        if (!b->d)
            exit(2);
    }
    memcpy(b->d + b->len, d, n);
    b->len += n;
}

static void plan_u32(Buf *plan, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };

    buf_add(plan, b, 4);
}

/* The picture's record: what the backend sends. */
void plan_picture(Buf *plan, const MtkVdecAu *au, const uint8_t *bytes)
{
    plan_u32(plan, au->surface);
    plan_u32(plan, au->refs);
    plan_u32(plan, (uint32_t)au->len);
    buf_add(plan, bytes, au->len);
}

/* No 00 00 00, 00 00 01, 00 00 02 or 00 00 03 inside a set (7.4.1). */
int emulates(const uint8_t *nal, size_t len)
{
    size_t i;

    for (i = 4; i + 2 < len; i++)
        if (!nal[i] && !nal[i + 1] && nal[i + 2] <= 3)
            return 1;
    return 0;
}

/* The first slice NAL unit of a picture: after its 00 00 01. */
static const uint8_t *first_nal(const H264Picture *pic, size_t *len)
{
    const uint8_t *s = pic->stream, *e = s + pic->stream_len, *p;

    for (p = s; p + 3 <= e; p++)
        if (p[0] == 0 && p[1] == 0 && p[2] == 1) {
            p += 3;
            *len = (size_t)(e - p);
            return p;
        }
    return NULL;
}

static int rebuild(void *ctx, const H264Picture *pic)
{
    Ctx *c = ctx;
    Rec *r;
    const uint8_t *nal;
    size_t len = 0;
    unsigned pps_id = 0, vw = 0, vh = 0;
    V383_DXVA_PicParams_H264 pp = pic->pp;
    V383_DXVA_Qmatrix_H264 qm = pic->qm;
    MtkVdecAu au;
    uint8_t *buf;
    size_t cap = pic->stream_len + 2 * MTK_H264_PS_BYTES;
    int k;

    nal = first_nal(pic, &len);
    if (!nal || mtk_h264_slice_pps_id(nal, len, &pps_id) || pps_id != pic->pps_id) {
        fprintf(stderr, "picture %zu: pic_parameter_set_id %u read, %u in the stream\n", c->nrec, pps_id,
                pic->pps_id);
        c->failed = 1;
        return -1;
    }
    /* What the application gives as the decode size: the visible width
     * and height, cropped on the right and at the bottom. */
    if (!pic->crop_left && !pic->crop_top) {
        vw = pic->width - pic->crop_right;
        vh = pic->height - pic->crop_bottom;
    }
    if (c->perturb)
        perturb(c, &pp, &qm);
    buf = malloc(cap);
    if (!buf)
        exit(2);
    /* A buffer too small for the access unit: refused, and the state is
     * as before, so the sets still go with the next call. */
    k = mtk_vdec_h264_au(&c->v, &pp, &qm, vw, vh, pic->stream, pic->stream_len, buf,
                         c->v.ps.sps_len ? 0 : pic->stream_len, &au);
    if (k != MTK_VDEC_E_SPACE) {
        fprintf(stderr, "picture %zu: an access unit too big for its buffer not refused (%d)\n", c->nrec, k);
        c->failed = 1;
    }
    k = mtk_vdec_h264_au(&c->v, &pp, &qm, vw, vh, pic->stream, pic->stream_len, buf, cap, &au);
    if (k < 0) {
        fprintf(stderr, "picture %zu: parameter sets refused (%d)\n", c->nrec, k);
        c->failed = 1;
        free(buf);
        return -1;
    }
    k = au.sets;
    if (au.surface != V383_PIC_INDEX(pic->pp.CurrPic) || au.len != pic->stream_len +
        ((k & MTK_H264_PS_SEND_SPS) ? c->v.ps.sps_len : 0) + ((k & MTK_H264_PS_SEND_PPS) ? c->v.ps.pps_len : 0) ||
        memcmp(buf + au.len - pic->stream_len, pic->stream, pic->stream_len)) {
        fprintf(stderr, "picture %zu: the access unit is not the sets and the slices\n", c->nrec);
        c->failed = 1;
    }
    if (mtk_h264_ps_build(&c->v.ps, &pp, &qm, pps_id, vw, vh) != 0) {
        fprintf(stderr, "picture %zu: the same sets built twice differ\n", c->nrec);
        c->failed = 1;
    }
    if (emulates(c->v.ps.sps, c->v.ps.sps_len) || emulates(c->v.ps.pps, c->v.ps.pps_len)) {
        fprintf(stderr, "picture %zu: a start code inside a set\n", c->nrec);
        c->failed = 1;
    }
    c->sps_sent += (k & MTK_H264_PS_SEND_SPS) != 0;
    c->pps_sent += (k & MTK_H264_PS_SEND_PPS) != 0;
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
    r->stream = malloc(pic->stream_len);
    if (!r->stream)
        exit(2);
    memcpy(r->stream, pic->stream, pic->stream_len);
    r->stream_len = pic->stream_len;
    r->crop[0] = pic->crop_left;
    r->crop[1] = pic->crop_right;
    r->crop[2] = pic->crop_top;
    r->crop[3] = pic->crop_bottom;
    return 0;
}

static int compare(void *ctx, const H264Picture *pic)
{
    Ctx *c = ctx;
    const Rec *r;
    size_t i = c->checked++;

    if (i >= c->nrec) {
        fprintf(stderr, "picture %zu: not in the original stream\n", i);
        c->failed = 1;
        return -1;
    }
    r = &c->rec[i];
    if (memcmp(&r->pp, &pic->pp, sizeof(r->pp))) {
        const uint8_t *a = (const uint8_t *)&r->pp, *b = (const uint8_t *)&pic->pp;
        size_t o;

        for (o = 0; o < sizeof(r->pp) && a[o] == b[o]; o++)
            ;
        fprintf(stderr, "picture %zu: DXVA_PicParams_H264 differs at byte %zu (%02x, rebuilt %02x)\n", i, o,
                a[o], b[o]);
        c->failed = 1;
    }
    /* Without the 8x8 transform the 8x8 lists are not used, and a PPS
     * with lists but no 8x8 transform leaves them to the fall-back rules. */
    if (memcmp(&r->qm.bScalingLists4x4, &pic->qm.bScalingLists4x4, sizeof(r->qm.bScalingLists4x4)) ||
        (V383_PP_GET(&r->pp, V383_PP_TRANSFORM_8X8, 1) &&
         memcmp(&r->qm.bScalingLists8x8, &pic->qm.bScalingLists8x8, sizeof(r->qm.bScalingLists8x8)))) {
        fprintf(stderr, "picture %zu: DXVA_Qmatrix_H264 differs\n", i);
        c->failed = 1;
    }
    if (r->stream_len != pic->stream_len || memcmp(r->stream, pic->stream, r->stream_len)) {
        fprintf(stderr, "picture %zu: slices differ\n", i);
        c->failed = 1;
    }
    if (!r->crop[0] && !r->crop[2] &&
        (pic->crop_left || pic->crop_top || pic->crop_right != r->crop[1] || pic->crop_bottom != r->crop[3])) {
        fprintf(stderr, "picture %zu: cropping %u,%u rebuilt %u,%u\n", i, r->crop[1], r->crop[3],
                pic->crop_right, pic->crop_bottom);
        c->failed = 1;
    }
    return 0;
}

static uint8_t *load(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *d;
    long n;

    if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET))
        return NULL;
    d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n)
        return NULL;
    fclose(f);
    *len = (size_t)n;
    return d;
}

/* Every picture size the levels allow, with long Exp-Golomb codes around
 * it: the sets never contain a start code, whatever their bits. */
static int sizes(void)
{
    V383_DXVA_PicParams_H264 pp;
    MtkH264Ps st;
    unsigned w, h, k, bad = 0, n = 0;

    memset(&pp, 0, sizeof(pp));
    V383_PP_SET(&pp, V383_PP_CHROMA_FORMAT_IDC, 2, 1);
    V383_PP_SET(&pp, V383_PP_FRAME_MBS_ONLY, 1, 1);
    pp.num_ref_frames = 16;
    pp.log2_max_frame_num_minus4 = 12;
    pp.log2_max_pic_order_cnt_lsb_minus4 = 12;
    pp.num_ref_idx_l0_active_minus1 = 31;
    pp.num_ref_idx_l1_active_minus1 = 31;
    pp.pic_init_qp_minus26 = -26;
    pp.pic_init_qs_minus26 = -26;
    pp.chroma_qp_index_offset = -12;
    pp.second_chroma_qp_index_offset = 12;
    mtk_h264_ps_init(&st);
    for (w = 1; w <= 512; w++)
        for (h = 1; h <= 512; h += 1 + (h > 64) * 7) {
            pp.wFrameWidthInMbsMinus1 = (unsigned short)(w - 1);
            pp.wFrameHeightInMbsMinus1 = (unsigned short)(h - 1);
            if (mtk_h264_ps_build(&st, &pp, NULL, (w * 7 + h) & 255, 16 * w - (w & 15), 16 * h - (h & 15)) < 0 ||
                emulates(st.sps, st.sps_len) || emulates(st.pps, st.pps_len))
                bad++;
            n++;
        }
    /* Widths whose code ends in eight or nine zeros, before every height,
     * at every bit position the fields before them can put them: the
     * longest runs of zeros these sets can have (18 bits, short of the 22
     * a start code needs, so the escaping in h264_ps.c is never used by
     * values in range). */
    for (w = 256; w <= 512; w += 256)
        for (h = 256; h <= 512; h++)
            for (k = 0; k < 13 * 13; k++) {
                pp.wFrameWidthInMbsMinus1 = (unsigned short)(w - 1);
                pp.wFrameHeightInMbsMinus1 = (unsigned short)(h - 1);
                pp.log2_max_frame_num_minus4 = (unsigned char)(k % 13);
                pp.log2_max_pic_order_cnt_lsb_minus4 = (unsigned char)(k / 13);
                if (mtk_h264_ps_build(&st, &pp, NULL, 0, 0, 0) < 0 || emulates(st.sps, st.sps_len))
                    bad++;
                n++;
            }
    if (bad)
        fprintf(stderr, "sizes: %u of %u sets refused or with a start code inside\n", bad, n);
    return bad != 0;
}

/* Which frame buffers the decoder has, as the backend follows them. */
static int tracking(void)
{
    V383_DXVA_PicParams_H264 pp;
    MtkVdec v;
    MtkVdecFrames *t = &v.frames;
    uint32_t sp = 0, su = 0;
    int bad = 0;
    unsigned i;

    mtk_vdec_init(&v);
    /* A surface the decoder does not have is its own frame buffer. */
    bad |= mtk_vdec_frames_target(t, 3) != 3 || mtk_vdec_frames_target(t, MTK_VDEC_SURFACES) != -1;
    mtk_vdec_frames_sent(t, 3, 3);
    mtk_vdec_frames_sent(t, 31, 31);
    mtk_vdec_frames_sent(t, MTK_VDEC_SURFACES, 3);
    bad |= t->held != (1ull << 3 | 1ull << 31) || mtk_vdec_frames_copy(t, &sp, &su);
    /* Surface 3 again while the decoder has it: the first spare, copied
     * into surface 3 once frame buffer 3 is back, and the decoder's frame
     * of surface 3 the spare's. */
    bad |= mtk_vdec_frames_target(t, 3) != MTK_VDEC_SURFACES;
    mtk_vdec_frames_sent(t, 3, MTK_VDEC_SURFACES);
    bad |= mtk_vdec_frames_of(t, 1u << 3 | 1u << 31) != (1ull << MTK_VDEC_SURFACES | 1ull << 31);
    bad |= mtk_vdec_frames_copy(t, &sp, &su) || mtk_vdec_frames_target(t, 3) != MTK_VDEC_SURFACES + 1;
    bad |= mtk_vdec_frames_back(t, 3) != 0 || mtk_vdec_frames_back(t, 3) != -1 ||
           mtk_vdec_frames_back(t, 4) != -1 || mtk_vdec_frames_back(t, MTK_VDEC_FRAMES) != -1;
    bad |= !mtk_vdec_frames_copy(t, &sp, &su) || sp != MTK_VDEC_SURFACES || su != 3 ||
           mtk_vdec_frames_copy(t, &sp, &su);
    /* A spare given back with its copy still due is not taken again. */
    bad |= mtk_vdec_frames_target(t, 31) != MTK_VDEC_SURFACES + 1;
    mtk_vdec_frames_sent(t, 31, MTK_VDEC_SURFACES + 1);
    bad |= mtk_vdec_frames_back(t, MTK_VDEC_SURFACES + 1) != 0 ||
           mtk_vdec_frames_target(t, 31) != MTK_VDEC_SURFACES + 2;
    /* Every spare in use: refused. */
    for (i = MTK_VDEC_SURFACES + 2; i < MTK_VDEC_FRAMES; i++)
        mtk_vdec_frames_sent(t, i - MTK_VDEC_SURFACES, i);
    mtk_vdec_frames_sent(t, 5, 5);
    bad |= mtk_vdec_frames_target(t, 5) != -1;

    /* References: unused entries, frames the stream skipped and surfaces
     * past the last are not the decoder's. */
    memset(&pp, 0, sizeof(pp));
    for (i = 0; i < 16; i++)
        pp.RefFrameList[i].bPicEntry = 0xFF;
    pp.RefFrameList[0].bPicEntry = V383_PIC_ENTRY(5, 0);
    pp.RefFrameList[1].bPicEntry = V383_PIC_ENTRY(7, 1);
    pp.RefFrameList[2].bPicEntry = V383_PIC_ENTRY(9, 0);
    pp.RefFrameList[3].bPicEntry = V383_PIC_ENTRY(40, 0);
    pp.NonExistingFrameFlags = 1u << 2;
    bad |= mtk_vdec_h264_refs(&pp) != (1u << 5 | 1u << 7);
    pp.CurrPic.bPicEntry = V383_PIC_ENTRY(40, 0);
    {
        static const uint8_t slice[] = { 0, 0, 1, 0x65, 0x88 };
        uint8_t buf[64];
        MtkVdecAu au;

        bad |= mtk_vdec_h264_au(&v, &pp, NULL, 0, 0, slice, sizeof(slice), buf, sizeof(buf), &au) !=
               MTK_VDEC_E_SURFACE;
        pp.CurrPic.bPicEntry = V383_PIC_ENTRY(1, 0);
        bad |= mtk_vdec_h264_au(&v, &pp, NULL, 0, 0, slice + 1, sizeof(slice) - 1, buf, sizeof(buf), &au) !=
               MTK_VDEC_E_SLICE;
    }
    if (bad)
        fprintf(stderr, "tracking: wrong result\n");
    return bad;
}

/* maliwddm's check of the MT6789's escapes (mtk_vdec_kmd.h). */
static int kmd_check(void)
{
    VDEC_KMD_CALL c;
    int bad = 0;

    memset(&c, 0, sizeof(c));
    c.Code = MW_ESCAPE_VDEC_CALL;
    c.Version = VDEC_KMD_VERSION;
    c.Ioctl = IOCTL_MTK_VDEC_OPEN;
    c.InSize = sizeof(MTK_VDEC_OPEN_IN);
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_OK;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 0) != VDEC_KMD_E_DEVICE;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c) - 1, 1) != VDEC_KMD_E_SIZE;
    c.OutSize = 4;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_E_LENGTH;
    c.OutSize = 0;
    c.InSize--;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_E_LENGTH;
    /* The VDPU383's calls are not the MT6789's. */
    c.Ioctl = IOCTL_VDPU383_RUN;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_E_CALL;
    c.Ioctl = VDEC_KMD_PROBE;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 0) != VDEC_KMD_OK;
    c.Version++;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_E_VERSION;
    c.Version--;
    c.Code++;
    bad |= mtk_vdec_kmd_check(&c, sizeof(c), 1) != VDEC_KMD_E_SIZE;
    if (bad)
        fprintf(stderr, "kmd_check: wrong result\n");
    return bad;
}

/* Parameter sets the decoder cannot be given are refused, not mangled. */
static int refusals(void)
{
    V383_DXVA_PicParams_H264 pp;
    MtkH264Ps st;
    int bad = 0;

    memset(&pp, 0, sizeof(pp));
    pp.wFrameWidthInMbsMinus1 = 10;
    pp.wFrameHeightInMbsMinus1 = 8;
    pp.num_ref_frames = 1;
    V383_PP_SET(&pp, V383_PP_CHROMA_FORMAT_IDC, 2, 1);
    V383_PP_SET(&pp, V383_PP_FRAME_MBS_ONLY, 1, 1);
    mtk_h264_ps_init(&st);
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 0, 0, 0) != (MTK_H264_PS_SEND_SPS | MTK_H264_PS_SEND_PPS);
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 0, 0, 0) != 0;
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 1, 0, 0) != MTK_H264_PS_SEND_PPS;
    pp.pic_order_cnt_type = 1;
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 1, 0, 0) != MTK_H264_E_POC1;
    pp.pic_order_cnt_type = 0;
    pp.num_slice_groups_minus1 = 1;
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 1, 0, 0) != MTK_H264_E_FMO;
    pp.num_slice_groups_minus1 = 0;
    pp.num_ref_frames = 17;
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 1, 0, 0) != MTK_H264_E_PARAM;
    /* Refusals leave the state as it was. */
    pp.num_ref_frames = 1;
    bad |= mtk_h264_ps_build(&st, &pp, NULL, 1, 0, 0) != 0;
    if (bad)
        fprintf(stderr, "refusals: wrong result\n");
    return bad;
}

static int put_file(const char *path, const char *mode, const void *d, size_t n)
{
    FILE *f = fopen(path, mode);

    if (!f || fwrite(d, 1, n, f) != n || fclose(f)) {
        fprintf(stderr, "%s: cannot write\n", path);
        return 1;
    }
    return 0;
}

int write_file(const char *path, const void *d, size_t n)
{
    return put_file(path, "wb", d, n);
}

static int append_file(const char *path, const void *d, size_t n)
{
    return put_file(path, "ab", d, n);
}

int write_plan(const char *path, size_t pictures, const Buf *plan)
{
    uint8_t head[12] = "MTKVDEC1";

    head[8] = (uint8_t)pictures;
    head[9] = (uint8_t)(pictures >> 8);
    head[10] = (uint8_t)(pictures >> 16);
    head[11] = (uint8_t)(pictures >> 24);
    return write_file(path, head, sizeof(head)) || append_file(path, plan->d, plan->len);
}

int main(int argc, char **argv)
{
    const char *path = NULL, *out = NULL, *plan = NULL;
    int perturb_all = 0;
    H264Parser p;
    Ctx c;
    uint8_t *d;
    size_t len, i;
    int a;

    for (a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--out") && a + 1 < argc)
            out = argv[++a];
        else if (!strcmp(argv[a], "--plan") && a + 1 < argc)
            plan = argv[++a];
        else if (!strcmp(argv[a], "--perturb"))
            perturb_all = 1;
        else
            path = argv[a];
    }
    if (refusals() || tracking() || kmd_check() || sizes() || hevc_checks() || vp9_checks())
        return 1;
    if (!path)
        return 0;
    d = load(path, &len);
    if (!d) {
        fprintf(stderr, "%s: cannot read\n", path);
        return 2;
    }
    if (hevc_probe(d, len)) {
        a = hevc_stream(path, d, len, out, plan, perturb_all);
        free(d);
        return a;
    }
    if (vp9_probe(d, len)) {
        a = vp9_stream(path, d, len, out, plan, perturb_all);
        free(d);
        return a;
    }
    memset(&c, 0, sizeof(c));
    c.perturb = perturb_all;
    c.seed = 1;
    mtk_vdec_init(&c.v);
    h264_init(&p, NULL, NULL);
    if (h264_run(&p, d, len, 0, rebuild, &c) || c.failed) {
        fprintf(stderr, "%s: %s\n", path, p.err[0] ? p.err : "rebuild failed");
        return 1;
    }
    h264_free(&p);
    h264_init(&p, NULL, NULL);
    if (h264_run(&p, c.out.d, c.out.len, 0, compare, &c) || c.failed || c.checked != c.nrec || !c.nrec) {
        fprintf(stderr, "%s: rebuilt stream: %s (%zu of %zu pictures)\n", path,
                p.err[0] ? p.err : c.nrec ? "differs" : "no pictures", c.checked, c.nrec);
        return 1;
    }
    h264_free(&p);
    if (out && write_file(out, c.out.d, c.out.len))
        return 2;
    if (plan && write_plan(plan, c.nrec, &c.plan))
        return 2;
    printf("%s%s: %zu pictures, %u SPS and %u PPS sent, the same DXVA from the rebuilt sets\n", path,
           c.perturb ? " (perturbed)" : "", c.nrec, c.sps_sent, c.pps_sent);
    for (i = 0; i < c.nrec; i++)
        free(c.rec[i].stream);
    free(c.rec);
    free(c.out.d);
    free(c.plan.d);
    free(d);
    return 0;
}
