// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 backend's VP9 frames (video/mtk/mtk_vdec.c, the check in
 * video/mtk/vp9_frame.c) on the host. A VP9 frame goes to the stock
 * decoder as DXVA hands it over, so what is tested is that every frame of
 * a stream, as the repository's VP9 parser turns it into DXVA (a frame at
 * a time, superframes split as DXVA hosts split them), is taken and sent
 * as it came; that the frames so sent, written as an IVF stream, give the
 * same DXVA when parsed again; and, with `make ffmpeg-check`, that FFmpeg
 * decodes both streams to the same pictures (hidden frames alone, no
 * superframes, no show_existing_frame, as the decoder gets them).
 *
 * --perturb changes, in turn, every DXVA value the check compares with
 * the frame and the bytes it reads, and each frame must then be refused
 * for that change; changes to the values it leaves alone (vp9_frame.h)
 * must be taken.
 *
 * Without a stream: random headers of every kind of frame, with the kinds
 * no test stream has (intra-only frames, profiles 1 and 3, RGB, sizes
 * from a reference, render sizes, superframe indexes), and DXVA's values
 * written to match, are taken, and refused when changed in the same way.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../tools/windows/vdectest/vp9parse.h"
#include "../../video/mtk/mtk_vdec.h"
#include "common.h"

enum { K_KEY, K_INTRA, K_INTER };

static unsigned kind_of(const V383_DXVA_PicParams_VP9 *pp)
{
    if (!V383_VP9_FRAME_TYPE(pp))
        return K_KEY;
    return V383_VP9_INTRA_ONLY(pp) ? K_INTRA : K_INTER;
}

static void set_flag(V383_DXVA_PicParams_VP9 *pp, unsigned pos, unsigned bits, unsigned v)
{
    unsigned m = ((1u << bits) - 1) << pos;

    pp->wFormatAndPictureInfoFlags = (unsigned short)((pp->wFormatAndPictureInfoFlags & ~m) | ((v << pos) & m));
}

/* Appends a superframe index naming frames of the sizes given. */
static size_t add_index(uint8_t *f, size_t len, const uint32_t *sizes, unsigned n)
{
    uint8_t m = (uint8_t)(0xC0 | (3 << 3) | (n - 1));
    size_t at = len;
    unsigned i, k;

    f[at++] = m;
    for (i = 0; i < n; i++)
        for (k = 0; k < 4; k++)
            f[at++] = (uint8_t)(sizes[i] >> (8 * k));
    f[at++] = m;
    return at;
}

#define CASES 34
#define SLACK 16        /* bytes a case may add to the frame */

/* Change k to a frame (pp, f, *len; *cap the buffer the access unit goes
 * into). Returns 0 when it does not apply, else 1 with *want what
 * mtk_vdec_vp9_au must then return. found: how the frame codes its size
 * when it is an inter frame (1 from a reference, 0 coded, -1 not known);
 * min: the bytes of the uncompressed header the check reads (0 not
 * known). */
static int change(unsigned k, V383_DXVA_PicParams_VP9 *pp, uint8_t *f, size_t *len, size_t *cap, int found,
                  unsigned min, int *want)
{
    unsigned kind = kind_of(pp), p3 = pp->profile == 3, err = V383_VP9_ERROR_RESILIENT(pp), i, s, pos;
    int inter = kind == K_INTER;
    uint32_t sizes[2];

    *want = MTK_VP9_E_FIELD;
    switch (k) {
    case 0:
        pp->profile = (unsigned char)((pp->profile + 1) & 3);
        return 1;
    case 1:
        set_flag(pp, V383_VP9_FLAG_FRAME_TYPE, 1, !V383_VP9_FRAME_TYPE(pp));
        return 1;
    case 2:
        set_flag(pp, V383_VP9_FLAG_SHOW_FRAME, 1, !V383_VP9_SHOW_FRAME(pp));
        return 1;
    case 3:
        set_flag(pp, V383_VP9_FLAG_ERROR_RESILIENT, 1, !err);
        return 1;
    case 4:     /* coded by key and intra-only frames alone */
        pp->BitDepthMinus8Luma = (unsigned char)(pp->BitDepthMinus8Luma + 2);
        *want = inter ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 5:
        pp->BitDepthMinus8Chroma = (unsigned char)(pp->BitDepthMinus8Chroma + 2);
        *want = inter ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 6:
        set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_X, 1, !V383_VP9_SUBSAMPLING_X(pp));
        *want = inter ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 7:
        set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_Y, 1, !V383_VP9_SUBSAMPLING_Y(pp));
        *want = inter ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 8:
        pp->width++;
        return 1;
    case 9:
        pp->height++;
        return 1;
    case 10:    /* not compared on a key frame */
        set_flag(pp, V383_VP9_FLAG_INTRA_ONLY, 1, !V383_VP9_INTRA_ONLY(pp));
        *want = kind == K_KEY ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 11:
        set_flag(pp, V383_VP9_FLAG_RESET_CTX, 2, V383_VP9_RESET_CTX(pp) + 1);
        *want = kind == K_KEY ? 0 : MTK_VP9_E_FIELD;
        return 1;
    case 12:    /* compared on inter frames alone */
        set_flag(pp, V383_VP9_FLAG_FRAME_CTX_IDX, 2, V383_VP9_FRAME_CTX_IDX(pp) + 1);
        *want = inter ? MTK_VP9_E_FIELD : 0;
        return 1;
    case 13:
        set_flag(pp, V383_VP9_FLAG_REFRESH_CTX, 1, !V383_VP9_REFRESH_CTX(pp));
        return 1;
    case 14:
        set_flag(pp, V383_VP9_FLAG_PARALLEL_MODE, 1, !V383_VP9_PARALLEL_MODE(pp));
        return 1;
    case 15:
        set_flag(pp, V383_VP9_FLAG_ALLOW_HP_MV, 1, !V383_VP9_ALLOW_HP_MV(pp));
        *want = inter ? MTK_VP9_E_FIELD : 0;
        return 1;
    case 16:
        pp->interp_filter = (unsigned char)((pp->interp_filter + 1) % 5);
        *want = inter ? MTK_VP9_E_FIELD : 0;
        return 1;
    case 17:
        pp->frame_refs[0].bPicEntry = (unsigned char)((V383_PIC_INDEX(pp->frame_refs[0]) + 1) & 31);
        *want = inter ? MTK_VP9_E_REFS : 0;
        return 1;
    case 18:
        pp->frame_refs[1].bPicEntry = 0xFF;
        *want = inter ? MTK_VP9_E_REFS : 0;
        return 1;
    case 19:
        pp->ref_frame_sign_bias[3] = (signed char)(pp->ref_frame_sign_bias[3] ^ 1);
        *want = inter ? MTK_VP9_E_REFS : 0;
        return 1;
    case 20:    /* the slot frame_refs[2] names emptied */
        if (!inter)
            return 0;
        s = V383_PIC_INDEX(pp->frame_refs[2]);
        for (i = 0; i < 8; i++)
            if (pp->ref_frame_map[i].bPicEntry != 0xFF && V383_PIC_INDEX(pp->ref_frame_map[i]) == s)
                pp->ref_frame_map[i].bPicEntry = 0xFF;
        *want = MTK_VP9_E_REFS;
        return 1;
    case 21:    /* the references' sizes: the frame's when it takes one */
        if (!inter || found < 0)
            return 0;
        for (i = 0; i < 8; i++)
            pp->ref_frame_coded_width[i]++;
        *want = found ? MTK_VP9_E_FIELD : 0;
        return 1;
    case 22:
        f[0] ^= 0x80;
        *want = MTK_VP9_E_MARKER;
        return 1;
    case 23:
        f[0] |= (uint8_t)(0x80 >> (4 + p3));
        *want = MTK_VP9_E_EXISTING;
        return 1;
    case 24:    /* a bit of the sync code */
        if (inter)
            return 0;
        pos = 8 + p3 + (kind == K_INTRA ? 1 + (err ? 0 : 2) : 0) + 3;
        f[pos >> 3] ^= (uint8_t)(0x80 >> (pos & 7));
        *want = MTK_VP9_E_MARKER;
        return 1;
    case 25:
        pp->uncompressed_header_size_byte_aligned = 2;
        *want = MTK_VP9_E_LENGTH;
        return 1;
    case 26:
        if (*len - pp->uncompressed_header_size_byte_aligned + 1 > 0xFFFF)
            return 0;
        pp->first_partition_size = (unsigned short)(*len - pp->uncompressed_header_size_byte_aligned + 1);
        *want = MTK_VP9_E_LENGTH;
        return 1;
    case 27:
        pp->first_partition_size = 0;
        *want = MTK_VP9_E_LENGTH;
        return 1;
    case 28:
        pp->uncompressed_header_size_byte_aligned = 0;
        *want = MTK_VP9_E_LENGTH;
        return 1;
    case 29:    /* a superframe of two frames, as DXVA hosts never send */
        sizes[0] = (uint32_t)*len;
        sizes[1] = 0;
        *len = add_index(f, *len, sizes, 2);
        *cap = *len;
        *want = MTK_VP9_E_SUPERFRAME;
        return 1;
    case 30:    /* an index naming the frame alone */
        sizes[0] = (uint32_t)*len;
        *len = add_index(f, *len, sizes, 1);
        *cap = *len;
        *want = 0;
        return 1;
    case 31:
        pp->CurrPic.bPicEntry = MTK_VDEC_SURFACES;
        *want = MTK_VDEC_E_SURFACE;
        return 1;
    case 32:
        *cap = *len - 1;
        *want = MTK_VDEC_E_SPACE;
        return 1;
    case 33:    /* the uncompressed header one byte short of the fields read */
        if (!min)
            return 0;
        pp->uncompressed_header_size_byte_aligned = (unsigned short)(min - 1);
        *want = MTK_VP9_E_LENGTH;
        return 1;
    }
    return 0;
}

/* Every change to the frame pp describes; the counts of refusals and of
 * changes taken. Returns 0, or 1 when one gave other than it should. */
static int changes(const V383_DXVA_PicParams_VP9 *pp0, const uint8_t *f0, size_t len0, int found, unsigned min,
                   const char *what, unsigned *refused, unsigned *taken, unsigned *made)
{
    uint8_t *f = malloc(len0 + SLACK), *out = malloc(len0 + SLACK);
    V383_DXVA_PicParams_VP9 pp;
    MtkVdecAu au;
    unsigned k;
    int want, got, bad = 0;

    if (!f || !out) {
        free(f);
        free(out);
        return 1;
    }
    for (k = 0; k < CASES; k++) {
        size_t len = len0, cap = len0 + SLACK;

        pp = *pp0;
        memcpy(f, f0, len0);
        if (!change(k, &pp, f, &len, &cap, found, min, &want))
            continue;
        if (made)
            made[k] |= want ? 1u << kind_of(pp0) : 8u << kind_of(pp0);
        got = mtk_vdec_vp9_au(&pp, f, len, out, cap, &au);
        if (got != want) {
            fprintf(stderr, "%s: change %u to a %s frame gave %d, not %d\n", what, k,
                    kind_of(pp0) == K_KEY ? "key" : kind_of(pp0) == K_INTRA ? "intra-only" : "inter", got, want);
            bad = 1;
        } else if (want) {
            ++*refused;
        } else {
            ++*taken;
        }
    }
    free(f);
    free(out);
    return bad;
}

/* ---------------------------------------------------------- random headers */

static unsigned rn(uint32_t *seed, unsigned n)
{
    *seed = *seed * 1664525u + 1013904223u;
    return (*seed >> 8) % n;
}

typedef struct Bw {
    uint8_t *d;
    size_t pos;
} Bw;

static void put(Bw *w, unsigned n, unsigned v)
{
    while (n--) {
        if ((v >> n) & 1)
            w->d[w->pos >> 3] |= (uint8_t)(0x80 >> (w->pos & 7));
        w->pos++;
    }
}

/* color_config() of a random frame, into pp. */
static void put_color(uint32_t *sd, Bw *w, unsigned profile, V383_DXVA_PicParams_VP9 *pp)
{
    unsigned depth = 8, cs = rn(sd, 8), ssx = 1, ssy = 1;

    if (profile >= 2) {
        unsigned twelve = rn(sd, 2);

        put(w, 1, twelve);
        depth = twelve ? 12 : 10;
    }
    put(w, 3, cs);
    if (cs != 7) {
        put(w, 1, rn(sd, 2));
        if (profile == 1 || profile == 3) {
            ssx = rn(sd, 2);
            ssy = rn(sd, 2);
            put(w, 1, ssx);
            put(w, 1, ssy);
            put(w, 1, 0);
        }
    } else {
        ssx = ssy = 0;
        if (profile == 1 || profile == 3)
            put(w, 1, 0);
    }
    pp->BitDepthMinus8Luma = pp->BitDepthMinus8Chroma = (unsigned char)(depth - 8);
    set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_X, 1, ssx);
    set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_Y, 1, ssy);
}

static void put_size(uint32_t *sd, Bw *w, V383_DXVA_PicParams_VP9 *pp)
{
    pp->width = 1 + rn(sd, 8192);
    pp->height = 1 + rn(sd, 8192);
    put(w, 16, pp->width - 1);
    put(w, 16, pp->height - 1);
}

static void put_render(uint32_t *sd, Bw *w)
{
    unsigned differs = rn(sd, 2);

    put(w, 1, differs);
    if (differs) {
        put(w, 16, rn(sd, 65536));
        put(w, 16, rn(sd, 65536));
    }
}

/* A random frame and DXVA's values for it; *found, *min as change(). */
static size_t random_frame(uint32_t *sd, uint8_t *f, V383_DXVA_PicParams_VP9 *pp, int *found, unsigned *min)
{
    static const unsigned literal_to_type[4] = {
        V383_VP9_EIGHTTAP_SMOOTH, V383_VP9_EIGHTTAP, V383_VP9_EIGHTTAP_SHARP, V383_VP9_BILINEAR
    };
    unsigned profile = rn(sd, 4), key = !rn(sd, 3), show = rn(sd, 2), err = !rn(sd, 4), intra_only = 0;
    unsigned i, n, fps, tail;
    Bw w = { f, 0 };

    memset(pp, 0, sizeof(*pp));
    memset(f, 0, 64);
    *found = -1;
    pp->CurrPic.bPicEntry = (unsigned char)rn(sd, MTK_VDEC_SURFACES);
    pp->profile = (unsigned char)profile;
    for (i = 0; i < 3; i++)
        pp->frame_refs[i].bPicEntry = 0xFF;
    for (i = 0; i < 8; i++) {
        pp->ref_frame_map[i].bPicEntry = rn(sd, 4) ? (unsigned char)rn(sd, MTK_VDEC_SURFACES) : 0xFF;
        pp->ref_frame_coded_width[i] = 1 + rn(sd, 8192);
        pp->ref_frame_coded_height[i] = 1 + rn(sd, 8192);
    }
    put(&w, 2, 2);
    put(&w, 1, profile & 1);
    put(&w, 1, profile >> 1);
    if (profile == 3)
        put(&w, 1, 0);
    put(&w, 1, 0);                      /* show_existing_frame */
    put(&w, 1, !key);
    put(&w, 1, show);
    put(&w, 1, err);
    set_flag(pp, V383_VP9_FLAG_FRAME_TYPE, 1, !key);
    set_flag(pp, V383_VP9_FLAG_SHOW_FRAME, 1, show);
    set_flag(pp, V383_VP9_FLAG_ERROR_RESILIENT, 1, err);
    if (key) {
        put(&w, 24, 0x498342);
        put_color(sd, &w, profile, pp);
        put_size(sd, &w, pp);
        put_render(sd, &w);
        /* What hosts leave in the fields a key frame does not code. */
        set_flag(pp, V383_VP9_FLAG_INTRA_ONLY, 1, rn(sd, 2));
        set_flag(pp, V383_VP9_FLAG_RESET_CTX, 2, rn(sd, 4));
    } else {
        unsigned reset = 0;

        if (!show)
            intra_only = rn(sd, 2);
        if (!err)
            reset = rn(sd, 4);
        if (!show)
            put(&w, 1, intra_only);
        if (!err)
            put(&w, 2, reset);
        set_flag(pp, V383_VP9_FLAG_INTRA_ONLY, 1, intra_only);
        set_flag(pp, V383_VP9_FLAG_RESET_CTX, 2, reset);
        if (intra_only) {
            put(&w, 24, 0x498342);
            if (profile) {
                put_color(sd, &w, profile, pp);
            } else {
                set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_X, 1, 1);
                set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_Y, 1, 1);
            }
            put(&w, 8, rn(sd, 256));    /* refresh_frame_flags */
            put_size(sd, &w, pp);
            put_render(sd, &w);
        } else {
            unsigned idx, k = rn(sd, 4), hp = rn(sd, 2), sw = rn(sd, 2), lit = rn(sd, 4);

            put(&w, 8, rn(sd, 256));
            for (i = 0; i < 3; i++) {
                unsigned sign = rn(sd, 2);

                idx = rn(sd, 8);
                if (pp->ref_frame_map[idx].bPicEntry == 0xFF)
                    pp->ref_frame_map[idx].bPicEntry = (unsigned char)rn(sd, MTK_VDEC_SURFACES);
                pp->frame_refs[i] = pp->ref_frame_map[idx];
                pp->ref_frame_sign_bias[1 + i] = (signed char)sign;
                put(&w, 3, idx);
                put(&w, 1, sign);
                if (i + 1 == k) {
                    pp->width = pp->ref_frame_coded_width[idx];
                    pp->height = pp->ref_frame_coded_height[idx];
                }
            }
            /* found_ref: none (the size coded) or the k-th */
            for (i = 0; i < 3; i++) {
                put(&w, 1, i + 1 == k);
                if (i + 1 == k)
                    break;
            }
            if (!k)
                put_size(sd, &w, pp);
            *found = k != 0;
            put_render(sd, &w);
            put(&w, 1, hp);
            put(&w, 1, sw);
            if (!sw)
                put(&w, 2, lit);
            set_flag(pp, V383_VP9_FLAG_ALLOW_HP_MV, 1, hp);
            pp->interp_filter = (unsigned char)(sw ? V383_VP9_SWITCHABLE : literal_to_type[lit]);
            pp->BitDepthMinus8Luma = pp->BitDepthMinus8Chroma = (unsigned char)(profile >= 2 ? 2 : 0);
            set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_X, 1, 1);
            set_flag(pp, V383_VP9_FLAG_SUBSAMPLING_Y, 1, 1);
        }
    }
    if (!err) {
        unsigned refresh = rn(sd, 2), parallel = rn(sd, 2);

        put(&w, 1, refresh);
        put(&w, 1, parallel);
        set_flag(pp, V383_VP9_FLAG_REFRESH_CTX, 1, refresh);
        set_flag(pp, V383_VP9_FLAG_PARALLEL_MODE, 1, parallel);
    } else {
        set_flag(pp, V383_VP9_FLAG_PARALLEL_MODE, 1, 1);
    }
    i = rn(sd, 4);
    put(&w, 2, i);                      /* frame_context_idx: hosts hand 0 on intra frames */
    set_flag(pp, V383_VP9_FLAG_FRAME_CTX_IDX, 2, key || intra_only ? 0 : i);
    *min = (unsigned)((w.pos + 7) / 8);
    /* The rest of the uncompressed header, the compressed header and the
     * tiles, made up; the frame ends with a byte no index ends with. */
    put(&w, rn(sd, 25), rn(sd, 1u << 24));
    n = (unsigned)((w.pos + 7) / 8);
    fps = 1 + rn(sd, 64);
    tail = fps + rn(sd, 64);
    for (i = 0; i < tail; i++)
        f[n + i] = (uint8_t)rn(sd, 256);
    pp->uncompressed_header_size_byte_aligned = (unsigned short)n;
    pp->first_partition_size = (unsigned short)fps;
    n += tail;
    f[n++] = 0;
    return n;
}

static int random_frames(void)
{
    static const unsigned expect[CASES] = {
        0x07, 0x07, 0x07, 0x07, 0x23, 0x23, 0x23, 0x23, 0x07, 0x07,     /* 0 to 9 */
        0x0e, 0x0e, 0x1c, 0x07, 0x07, 0x1c, 0x1c, 0x1c, 0x1c, 0x1c,     /* 10 to 19 */
        0x04, 0x24, 0x07, 0x07, 0x03, 0x07, 0x07, 0x07, 0x07, 0x07,     /* 20 to 29 */
        0x38, 0x07, 0x07, 0x07,
    };
    uint8_t f[256], out[256];
    V383_DXVA_PicParams_VP9 pp;
    unsigned i, kinds[3] = { 0, 0, 0 }, refused = 0, taken = 0, made[CASES];
    uint32_t seed = 9;
    MtkVdecAu au;
    int found, r;

    memset(made, 0, sizeof(made));
    for (i = 0; i < 20000; i++) {
        unsigned min;
        size_t len = random_frame(&seed, f, &pp, &found, &min);
        char what[48];

        snprintf(what, sizeof(what), "random frame %u", i);
        r = mtk_vdec_vp9_au(&pp, f, len, out, sizeof(out), &au);
        if (r || au.len != len || memcmp(out, f, len) || au.surface != V383_PIC_INDEX(pp.CurrPic) ||
            au.refs != mtk_vdec_vp9_refs(&pp)) {
            fprintf(stderr, "%s (profile %u, kind %u): refused with %d\n", what, pp.profile, kind_of(&pp), r);
            return 1;
        }
        kinds[kind_of(&pp)]++;
        if (changes(&pp, f, len, found, min, what, &refused, &taken, made))
            return 1;
    }
    if (!kinds[K_KEY] || !kinds[K_INTRA] || !kinds[K_INTER])
        return 1;
    /* Every change made to every kind of frame it applies to, refused
     * (bit 0 key, 1 intra-only, 2 inter) or taken (bits 3 to 5) as
     * vp9_frame.h has it. */
    for (i = 0; i < CASES; i++)
        if (made[i] != expect[i]) {
            fprintf(stderr, "random frames: change %u made 0x%x, not 0x%x\n", i, made[i], expect[i]);
            return 1;
        }
    return 0;
}

int vp9_checks(void)
{
    return random_frames();
}

/* ---------------------------------------------------------------- streams */

typedef struct VCtx {
    Buf out, plan;
    V383_DXVA_PicParams_VP9 *rec;
    size_t nrec, cap, checked;
    uint8_t *buf;
    size_t buf_cap;
    unsigned refused, taken;
    int perturb, failed;
} VCtx;

static void ivf_frame(Buf *b, const uint8_t *d, size_t n, uint64_t pts)
{
    uint8_t h[12];
    unsigned k;

    for (k = 0; k < 4; k++)
        h[k] = (uint8_t)(n >> (8 * k));
    for (k = 0; k < 8; k++)
        h[4 + k] = (uint8_t)(pts >> (8 * k));
    buf_add(b, h, sizeof(h));
    buf_add(b, d, n);
}

static int rebuild(void *ctx, const Vp9Picture *pic)
{
    VCtx *c = ctx;
    MtkVdecAu au;
    int r;

    if (pic->len > c->buf_cap) {
        free(c->buf);
        c->buf_cap = pic->len;
        c->buf = malloc(c->buf_cap);
    }
    if (c->nrec == c->cap) {
        c->cap = c->cap ? 2 * c->cap : 64;
        c->rec = realloc(c->rec, c->cap * sizeof(*c->rec));
    }
    if (!c->buf || !c->rec) {
        c->failed = 1;
        return -1;
    }
    r = mtk_vdec_vp9_au(&pic->pp, pic->data, pic->len, c->buf, c->buf_cap, &au);
    if (r || au.len != pic->len || memcmp(c->buf, pic->data, pic->len) ||
        au.surface != V383_PIC_INDEX(pic->pp.CurrPic) || au.refs != mtk_vdec_vp9_refs(&pic->pp) || au.sets) {
        fprintf(stderr, "frame %u: not sent as it came (%d)\n", pic->decode_index, r);
        c->failed = 1;
        return -1;
    }
    if (c->perturb && changes(&pic->pp, pic->data, pic->len, -1, 0, "stream", &c->refused, &c->taken, NULL)) {
        c->failed = 1;
        return -1;
    }
    ivf_frame(&c->out, c->buf, au.len, c->nrec);
    plan_picture(&c->plan, &au, c->buf);
    c->rec[c->nrec++] = pic->pp;
    return 0;
}

static int compare(void *ctx, const Vp9Picture *pic)
{
    VCtx *c = ctx;

    if (c->checked >= c->nrec || memcmp(&pic->pp, &c->rec[c->checked], sizeof(pic->pp))) {
        fprintf(stderr, "frame %u: other DXVA from the frames sent\n", pic->decode_index);
        c->failed = 1;
        return -1;
    }
    c->checked++;
    return 0;
}

int vp9_stream(const char *path, const uint8_t *d, size_t len, const char *out, const char *plan, int perturb)
{
    Vp9Parser *p = calloc(1, sizeof(*p));
    unsigned superframes, hidden, existing, k;
    VCtx c;
    int r = 1;

    memset(&c, 0, sizeof(c));
    c.perturb = perturb;
    if (!p)
        return 2;
    buf_add(&c.out, d, 32);             /* the IVF header, the frame count set below */
    vp9_init(p, NULL, NULL);
    p->dxva_only = 1;
    if (vp9_run(p, d, len, 0, rebuild, &c) || c.failed) {
        fprintf(stderr, "%s: %s\n", path, p->err[0] ? p->err : "a frame not taken");
        goto done;
    }
    superframes = p->superframes;
    hidden = p->hidden;
    existing = p->existing;
    for (k = 0; k < 4; k++)
        c.out.d[24 + k] = (uint8_t)(c.nrec >> (8 * k));
    vp9_init(p, NULL, NULL);
    p->dxva_only = 1;
    if (vp9_run(p, c.out.d, c.out.len, 0, compare, &c) || c.failed || c.checked != c.nrec || !c.nrec ||
        p->superframes || p->existing) {
        fprintf(stderr, "%s: frames sent: %s (%zu of %zu frames)\n", path,
                p->err[0] ? p->err : c.nrec ? "differ" : "none", c.checked, c.nrec);
        goto done;
    }
    if (out && write_file(out, c.out.d, c.out.len)) {
        r = 2;
        goto done;
    }
    if (plan && write_plan(plan, c.nrec, &c.plan)) {
        r = 2;
        goto done;
    }
    if (perturb)
        printf("%s (perturbed): %zu frames, %u changes refused, %u changes to values not compared taken\n", path,
               c.nrec, c.refused, c.taken);
    else
        printf("%s: %zu frames (%u hidden, %u superframes split, %u shown again not sent), sent as they came, "
               "the same DXVA from the frames sent\n", path, c.nrec, hidden, superframes, existing);
    r = 0;
done:
    free(p);
    free(c.out.d);
    free(c.plan.d);
    free(c.rec);
    free(c.buf);
    return r;
}
