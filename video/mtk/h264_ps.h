/* SPDX-License-Identifier: GPL-2.0 */
/*
 * h264_ps.h - the H.264 sequence and picture parameter sets of a DXVA
 * picture, for the MT6789's stock decoder (docs/MT6789-VIDEO.md, "DXVA on
 * a bitstream decoder").
 *
 * The stock decoder parses the bitstream itself: it is given Annex B data,
 * parameter sets first, and the slices as the application passed them.
 * DXVA hands over the parameter sets' values (DXVA_PicParams_H264,
 * DXVA_Qmatrix_H264) but not the sets, so they are written again here,
 * with every value the slices' decoding depends on equal to the stream's:
 *
 *   - seq_parameter_set_id 0; pic_parameter_set_id the slices' own (the
 *     slice headers name it);
 *   - profile_idc High (100), High 10 (110), High 4:2:2 (122) or High
 *     4:4:4 Predictive (244) from the chroma format and bit depths, so that
 *     every syntax element DXVA carries can be written;
 *   - level_idc the smallest whose frame size and DPB hold the picture and
 *     its references, at least 3.1 when DXVA says the stream's level is
 *     (MinLumaBipredSize8x8Flag);
 *   - gaps_in_frame_num_value_allowed_flag 1: the caller's parser already
 *     handled frame_num gaps (NonExistingFrameFlags);
 *   - mb_adaptive_frame_field_flag from the frame pictures seen
 *     (MbaffFrameFlag), kept over field pictures;
 *   - the cropping that gives the visible size, if the caller knows it;
 *   - VUI with only bitstream_restriction: no reordering, a DPB of the
 *     reference frames, so the decoder holds no frame for display order
 *     (DXVA keeps the display order itself);
 *   - the scaling lists DXVA gives, sent in the PPS when any is not flat.
 *
 * Not expressible: pic_order_cnt_type 1 (DXVA does not carry its offsets)
 * and slice groups (FMO). Those pictures are refused.
 *
 * Plain C, no operating system, no Mesa: the UMD and tests/mtkvdec-host
 * build it.
 */
#ifndef MTK_H264_PS_H
#define MTK_H264_PS_H

#include <stddef.h>
#include <stdint.h>

#include "../vdpu383/lib/v383_dxva.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_H264_PS_BYTES       1024    /* the largest set, start code and emulation prevention included */

/* mtk_h264_ps_build's results: the sets to send before this picture's slices. */
#define MTK_H264_PS_SEND_SPS    1
#define MTK_H264_PS_SEND_PPS    2

#define MTK_H264_E_PARAM        (-1)    /* a value outside H.264's range */
#define MTK_H264_E_POC1         (-2)    /* pic_order_cnt_type 1 */
#define MTK_H264_E_FMO          (-3)    /* slice groups */

typedef struct MtkH264Ps {
    unsigned mbaff;             /* mb_adaptive_frame_field_flag, from the frame pictures seen */
    size_t sps_len, pps_len;    /* the last sets built, 0 none */
    uint8_t sps[MTK_H264_PS_BYTES];
    uint8_t pps[MTK_H264_PS_BYTES];
} MtkH264Ps;

/* A decoder's first state: nothing built. */
void mtk_h264_ps_init(MtkH264Ps *st);

/* The SPS and PPS of one picture into st->sps and st->pps (Annex B, a
 * 4-byte start code each). qm NULL: flat. pps_id: the slices' (see
 * mtk_h264_slice_pps_id). visible_width, visible_height: the picture's
 * visible size in luma pixels, 0 to leave the coded size. Returns which
 * sets changed since the last call (MTK_H264_PS_SEND_*: the PPS goes again
 * with every SPS), or MTK_H264_E_*, after which st is as before. */
int mtk_h264_ps_build(MtkH264Ps *st, const V383_DXVA_PicParams_H264 *pp, const V383_DXVA_Qmatrix_H264 *qm,
                      unsigned pps_id, unsigned visible_width, unsigned visible_height);

/* The pic_parameter_set_id of a slice NAL unit (nal: its first byte, the
 * NAL header, after the start code). Returns 0, or -1 when it is not a
 * slice or too short. */
int mtk_h264_slice_pps_id(const uint8_t *nal, size_t len, unsigned *pps_id);

#ifdef __cplusplus
}
#endif

#endif
