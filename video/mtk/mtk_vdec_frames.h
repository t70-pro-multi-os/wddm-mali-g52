/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mtk_vdec_frames.h - which of the stock decoder's frame buffers holds
 * which DXVA surface's picture, for the MT6789 backend (mtk_vdec.c) and
 * for vcuhost --decode (vcodec/host/vdec_drive.c), which drives the
 * decoder as the backend will.
 *
 * The decoder keeps its references as frames, one per frame buffer, and
 * gives a frame buffer back on the VSI's free list once no picture needs
 * its frame; it must never be given a frame buffer it has not given back
 * (the stock driver never does). Frame buffers 0 to 31 are the DXVA
 * surfaces, and a picture goes into its surface's.
 *
 * H.264 marks references at the end of each picture, so after a picture
 * the decoder has exactly the next picture's references, and a surface
 * DXVA decodes into is never one the decoder has. HEVC drops the frames a
 * picture's reference picture set does not name when that picture starts
 * (8.3.2), so after a picture the decoder still has the frames the next
 * one drops, and an application that frees a surface in the spec's order
 * (C.5.2.2) can decode the next picture into one of them. That picture
 * goes into one of the backend's spare frame buffers (32 on) instead, and
 * is copied into its surface once the decoder gives the surface's frame
 * buffer back, which it does while decoding that very picture. The
 * decoder then refers to the spare for that picture, DXVA to the
 * surface: the same pixels.
 *
 * Header only, plain C, no C library calls.
 */
#ifndef MTK_VDEC_FRAMES_H
#define MTK_VDEC_FRAMES_H

#include <stdint.h>

#define MTK_VDEC_SURFACES       32      /* DXVA surface indexes 0 to 31, frame buffers 0 to 31 */
#define MTK_VDEC_SPARES         16      /* the backend's own, frame buffers 32 to 47: one per DPB picture */
#define MTK_VDEC_FRAMES         (MTK_VDEC_SURFACES + MTK_VDEC_SPARES)

typedef struct MtkVdecFrames {
    uint64_t held;                      /* bit f: the decoder has frame buffer f */
    uint64_t pending;                   /* bit f: spare f's picture still to be copied */
    uint8_t of[MTK_VDEC_SURFACES];      /* the frame buffer with surface s's picture */
    uint8_t to[MTK_VDEC_SPARES];        /* the surface a pending spare is copied into */
} MtkVdecFrames;

static inline void mtk_vdec_frames_init(MtkVdecFrames *t)
{
    unsigned s;

    t->held = 0;
    t->pending = 0;
    for (s = 0; s < MTK_VDEC_SURFACES; s++)
        t->of[s] = (uint8_t)s;
    for (s = 0; s < MTK_VDEC_SPARES; s++)
        t->to[s] = 0;
}

/* The frame buffer surface s's next picture goes into: s when the decoder
 * does not have it, else a spare the decoder does not have and no copy
 * waits on. -1: s is not a surface, or no spare is free. */
static inline int mtk_vdec_frames_target(const MtkVdecFrames *t, uint32_t s)
{
    unsigned f;

    if (s >= MTK_VDEC_SURFACES)
        return -1;
    if (!((t->held >> s) & 1))
        return (int)s;
    for (f = MTK_VDEC_SURFACES; f < MTK_VDEC_FRAMES; f++)
        if (!(((t->held | t->pending) >> f) & 1))
            return (int)f;
    return -1;
}

/* Surface s's picture was sent to the decoder in frame buffer f (from
 * mtk_vdec_frames_target). */
static inline void mtk_vdec_frames_sent(MtkVdecFrames *t, uint32_t s, uint32_t f)
{
    if (s >= MTK_VDEC_SURFACES || f >= MTK_VDEC_FRAMES)
        return;
    t->held |= 1ull << f;
    t->of[s] = (uint8_t)f;
    if (f >= MTK_VDEC_SURFACES) {
        t->pending |= 1ull << f;
        t->to[f - MTK_VDEC_SURFACES] = (uint8_t)s;
    }
}

/* Frame buffer f came back on the free list. Returns 0, or -1 when the
 * decoder did not have it (an entry the backend cannot trust). */
static inline int mtk_vdec_frames_back(MtkVdecFrames *t, uint32_t f)
{
    if (f >= MTK_VDEC_FRAMES || !((t->held >> f) & 1))
        return -1;
    t->held &= ~(1ull << f);
    return 0;
}

/* A copy now due: spare *spare into surface *surface, whose frame buffer
 * the decoder has given back. Returns 1 and forgets it (the caller copies
 * before the surface is read), or 0 when none is due. */
static inline int mtk_vdec_frames_copy(MtkVdecFrames *t, uint32_t *spare, uint32_t *surface)
{
    unsigned f;

    for (f = MTK_VDEC_SURFACES; f < MTK_VDEC_FRAMES; f++) {
        uint32_t s = t->to[f - MTK_VDEC_SURFACES];

        if (((t->pending >> f) & 1) && !((t->held >> s) & 1)) {
            t->pending &= ~(1ull << f);
            *spare = f;
            *surface = s;
            return 1;
        }
    }
    return 0;
}

/* The frame buffers of the surfaces in mask (bit s for surface s). */
static inline uint64_t mtk_vdec_frames_of(const MtkVdecFrames *t, uint32_t mask)
{
    uint64_t m = 0;
    unsigned s;

    for (s = 0; s < MTK_VDEC_SURFACES; s++)
        if ((mask >> s) & 1)
            m |= 1ull << t->of[s];
    return m;
}

#endif
