/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vp9_frame.h - a VP9 frame DXVA hands the MT6789 backend, checked against
 * its DXVA_PicParams_VP9 before it goes to the stock decoder as it came.
 *
 * DXVA's VP9 bitstream buffer holds the whole frame, uncompressed header
 * first, and the picture parameters are that header's values; the stock
 * decoder reads the header itself. So nothing is rebuilt: the backend sends
 * the frame, and checks that it is the frame the parameters describe and
 * that the reference slots it names hold the surfaces DXVA says, since the
 * backend follows the decoder's frames by DXVA's surfaces.
 *
 * Checked, from the VP9 Bitstream & Decoding Process Specification v0.6
 * (6.2, uncompressed_header()), up to frame_context_idx:
 *
 * - every frame: the frame marker; profile, frame_type, show_frame and
 *   error_resilient_mode as DXVA has them; show_existing_frame refused
 *   (there is nothing to decode, and DXVA hosts never send one);
 * - key and intra-only frames: the sync code; the bit depth and
 *   subsampling (4:2:0 at 8 bits for an intra-only frame of profile 0);
 *   the frame size;
 * - intra-only and inter frames: intra_only and reset_frame_context;
 * - inter frames: frame_refs[i] is ref_frame_map[ref_frame_idx[i]], with
 *   its sign bias; the frame size, from the reference it names
 *   (ref_frame_coded_width, ref_frame_coded_height) or coded;
 *   allow_high_precision_mv, the interpolation filter and
 *   frame_context_idx;
 * - every frame: refresh_frame_context and frame_parallel_decoding_mode;
 *   the fields read lie inside uncompressed_header_size_byte_aligned, and
 *   both headers inside the frame.
 *
 * On a key frame DXVA's intra_only, reset_frame_context and
 * frame_context_idx are not compared, nor frame_context_idx on an
 * intra-only frame: the frame does not code them or resets the context
 * anyway, and hosts leave other values there (FFmpeg keeps the previous
 * frame's intra_only and reset_frame_context on a key frame, FFmpeg and
 * Chromium hand frame_context_idx 0 on intra frames).
 *
 * A frame followed by a superframe index (VP9 Annex B) is taken when the
 * index names one frame; DXVA hosts split superframes, and one that names
 * more would have the decoder decode several frames into one surface.
 *
 * Plain C, no C library calls.
 */
#ifndef MTK_VP9_FRAME_H
#define MTK_VP9_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include "../vdpu383/lib/v383_dxva_vp9.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_VP9_E_LENGTH        (-40)   /* the headers past the frame, either of them empty, or the fields read past the first */
#define MTK_VP9_E_SUPERFRAME    (-41)   /* a superframe index naming more than one frame */
#define MTK_VP9_E_MARKER        (-42)   /* not a frame: the frame marker or the sync code */
#define MTK_VP9_E_EXISTING      (-43)   /* show_existing_frame */
#define MTK_VP9_E_FIELD         (-44)   /* a field other than DXVA's */
#define MTK_VP9_E_REFS          (-45)   /* frame_refs[] or their sign bias other than the slots the frame names */

/* 0 when frame (len bytes) is the frame pp describes; MTK_VP9_E_* not. */
int mtk_vp9_frame_check(const V383_DXVA_PicParams_VP9 *pp, const uint8_t *frame, size_t len);

#ifdef __cplusplus
}
#endif

#endif
