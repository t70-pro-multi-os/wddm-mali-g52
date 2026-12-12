/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mtk_vdec.h - what the MT6789 backend sends the stock decoder for each
 * DXVA picture, and which surfaces the decoder still reads
 * (docs/MT6789-VIDEO.md, "DXVA on a bitstream decoder").
 *
 * For each picture: the access unit (the parameter sets rebuilt from DXVA
 * when they changed, h264_ps.h and hevc_ps.h, then the slices: H.264's as
 * the application gave them, HEVC's with their headers written again; a
 * VP9 frame as it came, once checked against DXVA, vp9_frame.h), the DXVA
 * surface it goes into (CurrPic) and the surfaces of its references. The decoder keeps its references as frames: a frame buffer
 * is the decoder's from its decode until it comes back on the VSI's free
 * list, and the backend never decodes into one the decoder still has; an
 * HEVC picture whose surface the decoder still has goes into a spare
 * frame buffer and is copied (mtk_vdec_frames.h).
 *
 * Plain C, no C library calls but memcpy, no Mesa headers: the UMD and the
 * host tests (tests/mtkvdec-host) build it.
 */
#ifndef MTK_VDEC_H
#define MTK_VDEC_H

#include <stddef.h>
#include <stdint.h>

#include "h264_ps.h"
#include "hevc_ps.h"
#include "mtk_vdec_frames.h"
#include "vp9_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_VDEC_E_SLICE        (-10)   /* the first NAL unit is not a slice, or its PPS id is unreadable */
#define MTK_VDEC_E_SPACE        (-11)   /* the access unit does not fit the buffer */
#define MTK_VDEC_E_SURFACE      (-12)   /* CurrPic outside 0 to 31 */

typedef struct MtkVdec {
    MtkH264Ps ps;               /* an H.264 decoder's */
    MtkHevcPs hevc;             /* an HEVC decoder's */
    MtkVdecFrames frames;       /* which frame buffers the decoder has, and whose pictures */
    unsigned sets_sent;         /* pictures sent with a set before their slices */
} MtkVdec;

/* One picture as the decoder gets it. */
typedef struct MtkVdecAu {
    uint32_t surface;           /* the frame buffer: CurrPic's surface */
    uint32_t refs;              /* bit s: surface s holds a reference (frames the stream skipped left out) */
    size_t len;                 /* the access unit's bytes, in the caller's buffer */
    int sets;                   /* MTK_H264_PS_SEND_*, MTK_HEVC_PS_SEND_* sent before the slices; 0 for VP9 */
} MtkVdecAu;

void mtk_vdec_init(MtkVdec *v);

/* The access unit of one H.264 picture into buf (cap bytes): slices are
 * the picture's slice NAL units, each behind a 00 00 01 start code, as
 * DXVA gives them with ConfigBitstreamRaw 2. visible_width,
 * visible_height as mtk_h264_ps_build. Returns 0 and *au, or
 * MTK_H264_E_*, MTK_VDEC_E_*; v is then as before. */
int mtk_vdec_h264_au(MtkVdec *v, const V383_DXVA_PicParams_H264 *pp, const V383_DXVA_Qmatrix_H264 *qm,
                     unsigned visible_width, unsigned visible_height, const uint8_t *slices, size_t len,
                     uint8_t *buf, size_t cap, MtkVdecAu *au);

/* The surfaces of pp's references (bit s for surface s). */
uint32_t mtk_vdec_h264_refs(const V383_DXVA_PicParams_H264 *pp);

/* The same for one HEVC picture: slices are its slice segment NAL units,
 * each behind a 00 00 01 start code (DXVA_Slice_HEVC_Short's), and each
 * goes with its header written again (mtk_hevc_slice). Returns 0 and
 * *au, or MTK_HEVC_E_*, MTK_VDEC_E_*; v is then as before. */
int mtk_vdec_hevc_au(MtkVdec *v, const V383_DXVA_PicParams_HEVC *pp, const V383_DXVA_Qmatrix_HEVC *qm,
                     unsigned visible_width, unsigned visible_height, const uint8_t *slices, size_t len,
                     uint8_t *buf, size_t cap, MtkVdecAu *au);

/* The surfaces of an HEVC picture's references: RefPicList. */
uint32_t mtk_vdec_hevc_refs(const V383_DXVA_PicParams_HEVC *pp);

/* One VP9 frame: frame is the bitstream buffer's (len bytes, uncompressed
 * header first), copied into buf as it came once mtk_vp9_frame_check finds
 * it is the frame pp describes. Returns 0 and *au, or MTK_VP9_E_*,
 * MTK_VDEC_E_*. */
int mtk_vdec_vp9_au(const V383_DXVA_PicParams_VP9 *pp, const uint8_t *frame, size_t len, uint8_t *buf,
                    size_t cap, MtkVdecAu *au);

/* The surfaces of a VP9 frame's eight reference slots (ref_frame_map), as
 * they are when it starts: the frames the decoder holds then. */
uint32_t mtk_vdec_vp9_refs(const V383_DXVA_PicParams_VP9 *pp);

#ifdef __cplusplus
}
#endif

#endif
