/* SPDX-License-Identifier: GPL-2.0 */
/*
 * hevc_ps.h - the HEVC parameter sets of a DXVA picture, and its slice
 * segment headers made to stand without the SPS's reference picture sets,
 * for the MT6789's stock decoder (docs/MT6789-VIDEO.md, "DXVA on a
 * bitstream decoder").
 *
 * The stock decoder parses the bitstream itself. DXVA hands over the
 * parameter sets' values (DXVA_PicParams_HEVC, DXVA_Qmatrix_HEVC) and the
 * slice segments as the stream has them, so the VPS, SPS and PPS are
 * written again here with every value the slices' decoding depends on
 * equal to the stream's:
 *
 *   - video_parameter_set_id, seq_parameter_set_id and
 *     pic_parameter_set_id 0, and every slice segment header names PPS 0;
 *   - general_profile_idc Main (1) or Main 10 (2) from the bit depths, the
 *     smallest level whose picture size, DPB and tiles hold the picture
 *     (table A.8), and seven sub-layers, which holds any temporal id a
 *     slice has (DXVA does not say how many the stream has);
 *   - sps_max_dec_pic_buffering_minus1 DXVA's and no reordering
 *     (sps_max_num_reorder_pics 0): the decoder holds no frame for display
 *     order, which DXVA keeps itself;
 *   - the cropping that gives the visible size, if the caller knows it;
 *   - the scaling lists DXVA gives, coded in the PPS;
 *   - no reference picture sets and no long-term pictures in the SPS:
 *     DXVA carries neither, only the picture's own references. Every slice
 *     segment header is written again with the picture's sets coded in
 *     it (mtk_hevc_slice): its short-term pictures from RefPicList and
 *     PicOrderCntValList, used when they are in RefPicSetStCurrBefore or
 *     After, and its long-term pictures, RefPicSetLtCurr's in its order,
 *     by their full picture order counts where the coded MSB cycles allow
 *     it and by their LSBs where no other picture has them (references
 *     neither can code are refused). The rest of the header and the slice
 *     data are the stream's.
 *
 * Not expressible: other chroma formats and bit depths (DXVA's range
 * extension structure is not taken). Those pictures are refused.
 *
 * Plain C, no operating system, no Mesa: the UMD and tests/mtkvdec-host
 * build it.
 */
#ifndef MTK_HEVC_PS_H
#define MTK_HEVC_PS_H

#include <stddef.h>
#include <stdint.h>

#include "../vdpu383/lib/v383_dxva_hevc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_HEVC_VPS_BYTES      64      /* the largest set, start code and emulation prevention included */
#define MTK_HEVC_SPS_BYTES      256
#define MTK_HEVC_PPS_BYTES      4096    /* every scaling list coded */

/* mtk_hevc_ps_build's results: the sets to send before this picture's slices. */
#define MTK_HEVC_PS_SEND_VPS    1
#define MTK_HEVC_PS_SEND_SPS    2
#define MTK_HEVC_PS_SEND_PPS    4

#define MTK_HEVC_E_PARAM        (-1)    /* a value outside HEVC's range */
#define MTK_HEVC_E_PROFILE      (-2)    /* not Main or Main 10 */
#define MTK_HEVC_E_SLICE        (-3)    /* not a slice segment, or a header that cannot be read */
#define MTK_HEVC_E_REFS         (-4)    /* references the slice header cannot code */
#define MTK_HEVC_E_SPACE        (-5)    /* the output does not fit */

typedef struct MtkHevcPs {
    size_t vps_len, sps_len, pps_len;   /* the last sets built, 0 none */
    uint8_t vps[MTK_HEVC_VPS_BYTES];
    uint8_t sps[MTK_HEVC_SPS_BYTES];
    uint8_t pps[MTK_HEVC_PPS_BYTES];
} MtkHevcPs;

/* A decoder's first state: nothing built. */
void mtk_hevc_ps_init(MtkHevcPs *st);

/* The VPS, SPS and PPS of one picture into st (Annex B, a 4-byte start
 * code each). qm is read only when scaling_list_enabled_flag is set (DXVA
 * sends the matrix only then); NULL then means the default lists.
 * visible_width, visible_height: the picture's visible size in luma
 * samples, 0 to leave the coded size. Returns which sets changed since the
 * last call (MTK_HEVC_PS_SEND_*: the VPS and PPS go again with every SPS),
 * or MTK_HEVC_E_*, after which st is as before. */
int mtk_hevc_ps_build(MtkHevcPs *st, const V383_DXVA_PicParams_HEVC *pp, const V383_DXVA_Qmatrix_HEVC *qm,
                      unsigned visible_width, unsigned visible_height);

/* One slice segment NAL unit of pp's picture (nal, len: from its NAL
 * header, without the start code or trailing zero bytes) as it goes with
 * the sets mtk_hevc_ps_build writes: 00 00 01, then the NAL unit with its
 * header written again (see above), into out (cap bytes). Returns the
 * bytes written, or MTK_HEVC_E_*. */
long mtk_hevc_slice(const V383_DXVA_PicParams_HEVC *pp, const uint8_t *nal, size_t len, uint8_t *out,
                    size_t cap);

#ifdef __cplusplus
}
#endif

#endif
