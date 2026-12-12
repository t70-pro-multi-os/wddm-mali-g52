// SPDX-License-Identifier: GPL-2.0
/*
 * vp9_frame.c - a VP9 frame checked against its DXVA_PicParams_VP9
 * (vp9_frame.h).
 */
#include "vp9_frame.h"

#define CS_RGB  7

typedef struct Rd {
    const uint8_t *d;
    size_t bits;            /* readable: the uncompressed header's */
    size_t pos;
    int over;               /* a read past it */
} Rd;

static unsigned rd(Rd *r, unsigned n)
{
    unsigned v = 0;

    while (n--) {
        v <<= 1;
        if (r->pos >= r->bits) {
            r->over = 1;
            continue;
        }
        v |= (r->d[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u;
        r->pos++;
    }
    return v;
}

static int no_surface(V383_DXVA_PicEntry_VPx e)
{
    return e.bPicEntry == 0xFF || e.bPicEntry == 0x7F;
}

static int sync_code(Rd *r)
{
    unsigned a = rd(r, 8), b = rd(r, 8), c = rd(r, 8);

    return a != 0x49 || b != 0x83 || c != 0x42;
}

/* color_config(): the bit depth and subsampling other than DXVA's. */
static int color_config(Rd *r, const V383_DXVA_PicParams_VP9 *pp, unsigned profile)
{
    unsigned depth = 8, ssx = 1, ssy = 1;

    if (profile >= 2)
        depth = rd(r, 1) ? 12 : 10;
    if (rd(r, 3) != CS_RGB) {
        rd(r, 1);                               /* color_range */
        if (profile == 1 || profile == 3) {
            ssx = rd(r, 1);
            ssy = rd(r, 1);
            rd(r, 1);                           /* reserved_zero */
        }
    } else {
        ssx = ssy = 0;
        if (profile == 1 || profile == 3)
            rd(r, 1);                           /* reserved_zero */
    }
    return depth - 8 != pp->BitDepthMinus8Luma || depth - 8 != pp->BitDepthMinus8Chroma ||
           ssx != V383_VP9_SUBSAMPLING_X(pp) || ssy != V383_VP9_SUBSAMPLING_Y(pp);
}

/* frame_size(): other than DXVA's. */
static int frame_size(Rd *r, const V383_DXVA_PicParams_VP9 *pp)
{
    unsigned w = rd(r, 16) + 1, h = rd(r, 16) + 1;

    return w != pp->width || h != pp->height;
}

static void render_size(Rd *r)
{
    if (rd(r, 1)) {
        rd(r, 16);
        rd(r, 16);
    }
}

/* The frame's bytes in front of a superframe index (Annex B) that names
 * it alone, or all of them. -1: an index naming more than one frame. */
static int frame_bytes(const uint8_t *d, size_t len, size_t *n)
{
    size_t frames, size, idx;
    uint8_t m;

    *n = len;
    if (!len)
        return 0;
    m = d[len - 1];
    if ((m & 0xE0) != 0xC0)
        return 0;
    frames = (m & 7u) + 1;
    size = ((m >> 3) & 3u) + 1;
    idx = 2 + size * frames;
    if (len < idx || d[len - idx] != m)
        return 0;
    if (frames > 1)
        return -1;
    *n = len - idx;
    return 0;
}

int mtk_vp9_frame_check(const V383_DXVA_PicParams_VP9 *pp, const uint8_t *frame, size_t len)
{
    static const unsigned literal_to_type[4] = {
        V383_VP9_EIGHTTAP_SMOOTH, V383_VP9_EIGHTTAP, V383_VP9_EIGHTTAP_SHARP, V383_VP9_BILINEAR
    };
    unsigned profile, key, show, err, intra_only = 0, reset = 0, refresh, parallel, ctx, i;
    int e = 0, bad;
    Rd r;
    size_t n;

    if (frame_bytes(frame, len, &n))
        return MTK_VP9_E_SUPERFRAME;
    if (!pp->uncompressed_header_size_byte_aligned || !pp->first_partition_size ||
        (size_t)pp->uncompressed_header_size_byte_aligned + pp->first_partition_size > n)
        return MTK_VP9_E_LENGTH;
    r.d = frame;
    r.bits = (size_t)pp->uncompressed_header_size_byte_aligned * 8;
    r.pos = 0;
    r.over = 0;

    if (rd(&r, 2) != 2)
        return MTK_VP9_E_MARKER;
    profile = rd(&r, 1);
    profile |= rd(&r, 1) << 1;
    if (profile == 3)
        rd(&r, 1);                              /* reserved_zero */
    if (rd(&r, 1))
        return MTK_VP9_E_EXISTING;
    key = !rd(&r, 1);
    show = rd(&r, 1);
    err = rd(&r, 1);
    if (profile != pp->profile || key != !V383_VP9_FRAME_TYPE(pp) || show != V383_VP9_SHOW_FRAME(pp) ||
        err != V383_VP9_ERROR_RESILIENT(pp))
        e = MTK_VP9_E_FIELD;
    else if (key) {
        bad = sync_code(&r);
        if (bad)
            e = MTK_VP9_E_MARKER;
        bad = color_config(&r, pp, profile);
        bad |= frame_size(&r, pp);
        render_size(&r);
        if (bad && !e)
            e = MTK_VP9_E_FIELD;
    } else {
        if (!show)
            intra_only = rd(&r, 1);
        if (!err)
            reset = rd(&r, 2);
        if (intra_only != V383_VP9_INTRA_ONLY(pp) || reset != V383_VP9_RESET_CTX(pp)) {
            e = MTK_VP9_E_FIELD;
        } else if (intra_only) {
            bad = sync_code(&r);
            if (bad)
                e = MTK_VP9_E_MARKER;
            if (profile)
                bad = color_config(&r, pp, profile);
            else
                bad = pp->BitDepthMinus8Luma || pp->BitDepthMinus8Chroma || !V383_VP9_SUBSAMPLING_X(pp) ||
                      !V383_VP9_SUBSAMPLING_Y(pp);
            rd(&r, 8);                          /* refresh_frame_flags */
            bad |= frame_size(&r, pp);
            render_size(&r);
            if (bad && !e)
                e = MTK_VP9_E_FIELD;
        } else {
            unsigned idx[3], found = 0;

            rd(&r, 8);                          /* refresh_frame_flags */
            for (i = 0; i < 3; i++) {
                unsigned sign;

                idx[i] = rd(&r, 3);
                sign = rd(&r, 1);
                if (no_surface(pp->ref_frame_map[idx[i]]) || no_surface(pp->frame_refs[i]) ||
                    V383_PIC_INDEX(pp->frame_refs[i]) != V383_PIC_INDEX(pp->ref_frame_map[idx[i]]) ||
                    sign != (unsigned)pp->ref_frame_sign_bias[1 + i])
                    e = MTK_VP9_E_REFS;
            }
            /* frame_size_with_refs(): the size of the first reference
             * found_ref names, else coded. */
            for (i = 0; i < 3 && !found; i++)
                found = rd(&r, 1);
            if (found)
                bad = pp->ref_frame_coded_width[idx[i - 1]] != pp->width ||
                      pp->ref_frame_coded_height[idx[i - 1]] != pp->height;
            else
                bad = frame_size(&r, pp);
            render_size(&r);
            bad |= rd(&r, 1) != V383_VP9_ALLOW_HP_MV(pp);
            i = rd(&r, 1) ? V383_VP9_SWITCHABLE : literal_to_type[rd(&r, 2)];
            bad |= i != pp->interp_filter;
            if (bad && !e)
                e = MTK_VP9_E_FIELD;
        }
    }
    if (!e) {
        if (!err) {
            refresh = rd(&r, 1);
            parallel = rd(&r, 1);
        } else {
            refresh = 0;
            parallel = 1;
        }
        ctx = rd(&r, 2);                        /* frame_context_idx */
        if (refresh != V383_VP9_REFRESH_CTX(pp) || parallel != V383_VP9_PARALLEL_MODE(pp) ||
            (!key && !intra_only && ctx != V383_VP9_FRAME_CTX_IDX(pp)))
            e = MTK_VP9_E_FIELD;
    }
    /* Fields read past the uncompressed header were not the frame's. */
    if (r.over)
        return MTK_VP9_E_LENGTH;
    return e;
}
