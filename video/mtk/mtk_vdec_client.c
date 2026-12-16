/* SPDX-License-Identifier: GPL-2.0 */
#include "mtk_vdec_client.h"
#include "mtk_vdec_kmd.h"
#include "mtk_vdec_output.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ACCESS_UNIT (16u << 20)
#define MAX_FRAME (64u << 20)

struct MtkVdecClient {
    MtkVdecCall call;
    void *ctx;
    vdec_codec codec;
    unsigned width, height;
    MtkVdec state;
    MTK_VDEC_STATUS_OUT status;
    uint32_t known;
    uint8_t *stream, *raw, *output;
    size_t raw_cap, output_cap;
    int failed;
};

static int error(char *err, size_t errlen, const char *text, int code)
{
    if (err && errlen)
        snprintf(err, errlen, "%s (%d)", text, code);
    return -1;
}

static int reserve(uint8_t **data, size_t *capacity, size_t size)
{
    uint8_t *p;

    if (*capacity >= size)
        return 0;
    p = (uint8_t *)realloc(*data, size);
    if (!p)
        return -1;
    *data = p;
    *capacity = size;
    return 0;
}

MtkVdecClient *mtk_vdec_client_create(vdec_codec codec, unsigned width, unsigned height,
                                      MtkVdecCall call, void *ctx, char *err, size_t errlen)
{
    MtkVdecClient *d;
    MTK_VDEC_OPEN_IN open = {0};
    int result;

    if (!call || !width || !height || (codec != VDEC_CODEC_H264 && codec != VDEC_CODEC_HEVC)) {
        error(err, errlen, "MediaTek decoder description", codec);
        return NULL;
    }
    d = (MtkVdecClient *)calloc(1, sizeof(*d));
    if (!d) {
        error(err, errlen, "MediaTek decoder state allocation", 0);
        return NULL;
    }
    open.Codec = codec == VDEC_CODEC_H264 ? MTK_VDEC_CODEC_H264 : MTK_VDEC_CODEC_HEVC;
    open.Planes = 2;
    open.Width = width;
    open.Height = height;
    result = call(ctx, IOCTL_MTK_VDEC_OPEN, &open, sizeof(open), NULL, 0);
    if (result) {
        free(d);
        error(err, errlen, "MediaTek decoder OPEN", result);
        return NULL;
    }
    d->call = call;
    d->ctx = ctx;
    d->codec = codec;
    d->width = width;
    d->height = height;
    d->status.NextFrame = MTK_VDEC_NO_FRAME;
    mtk_vdec_init(&d->state);
    return d;
}

void mtk_vdec_client_destroy(MtkVdecClient *d)
{
    if (!d)
        return;
    free(d->stream);
    free(d->raw);
    free(d->output);
    free(d);
}

static int send(MtkVdecClient *d, unsigned code, const void *input, unsigned length)
{
    int result = d->call(d->ctx, code, input, length, &d->status, sizeof(d->status));

    if (!result) {
        if (d->status.Held >> MTK_VDEC_FRAMES)
            return -1;
        d->state.frames.held = d->status.Held;
    }
    return result;
}

static int copy_frame(MtkVdecClient *d, unsigned index, vdec_picture *out)
{
    const MTK_VDEC_LAYOUT *layout = &d->status.NextLayout;
    MTK_VDEC_COPY_IN request = {0};
    MTK_VDEC_COPY_OUT reply = {0};
    MtkVdecOutput info;
    const uint8_t *planes[2];
    size_t sizes[2], total;
    int result;

    if (d->status.NextFrame != index || layout->BitDepth != 8 || mtk_vdec_output_info(layout, &info))
        return -1;

    sizes[0] = layout->PlaneBytes[0];
    sizes[1] = layout->PlaneBytes[1];
    if (!sizes[0] || !sizes[1] || sizes[0] >= MAX_FRAME || sizes[1] > MAX_FRAME - sizes[0] ||
        info.bytes > MAX_FRAME)
        return -1;
    total = sizes[0] + sizes[1];
    if (reserve(&d->raw, &d->raw_cap, total) || reserve(&d->output, &d->output_cap, info.bytes))
        return -1;

    planes[0] = d->raw;
    planes[1] = d->raw + sizes[0];
    for (unsigned i = 0; i < 2; ++i) {
        request.Plane[i] = (uintptr_t)planes[i];
        request.Capacity[i] = (unsigned)sizes[i];
    }
    request.Frame = index;
    result = d->call(d->ctx, IOCTL_MTK_VDEC_COPY, &request, sizeof(request), &reply, sizeof(reply));
    if (result)
        return result;
    if (memcmp(layout, &reply.Layout, sizeof(*layout)) ||
        mtk_vdec_output_copy(&reply.Layout, planes, sizes, d->output, d->output_cap))
        return -1;

    memset(out, 0, sizeof(*out));
    out->data = d->output;
    out->stride = info.stride;
    out->luma_rows = info.luma_rows;
    out->width = info.width;
    out->height = info.height;
    return 0;
}

int mtk_vdec_client_submit(MtkVdecClient *d, const MtkVdecAu *au, const uint8_t *bytes,
                           vdec_picture *out, char *err, size_t errlen)
{
    MTK_VDEC_SUBMIT_IN in = {0};
    MTK_VDEC_RESET_IN drain = {MTK_VDEC_DRAIN, 0};
    const char *failed = "MediaTek decoder state";
    unsigned replay;
    int frame, result = 0;

    if (!d || d->failed || !au || !out || !bytes || !au->len || au->len > MAX_ACCESS_UNIT ||
        au->surface >= MTK_VDEC_SURFACES || (au->refs & ~d->known) ||
        (mtk_vdec_frames_of(&d->state.frames, au->refs) & ~d->state.frames.held))
        return error(err, errlen, failed, 0);

    in.Data = (uintptr_t)bytes;
    in.Bytes = (unsigned)au->len;
    if (!d->status.Layout.Width) {
        failed = "MediaTek sequence header";
        in.Frame = MTK_VDEC_NO_FRAME;
        result = send(d, IOCTL_MTK_VDEC_SUBMIT, &in, sizeof(in));
        if (result || !(d->status.Changed & MTK_VDEC_RES_CHANGE) || !d->status.ReplayInput ||
            !d->status.Layout.Width)
            goto fail;
    }

    /* Replaying a picture after a header, a format change or a request for
     * a frame buffer always uses the kernel's original access unit. */
    for (replay = 0; replay < 4; ++replay) {
        unsigned changed;

        failed = "MediaTek decoder SUBMIT";
        frame = mtk_vdec_frames_target(&d->state.frames, au->surface);
        if (frame < 0)
            goto fail;
        in.Frame = (unsigned)frame;
        if (d->status.ReplayInput) {
            in.Data = 0;
            in.Bytes = 0;
        }
        result = send(d, IOCTL_MTK_VDEC_SUBMIT, &in, sizeof(in));
        if (result)
            goto fail;
        changed = d->status.Changed;
        if (changed & (MTK_VDEC_HW_NOT_SUPPORT | MTK_VDEC_NEED_SEQ_HEADER | MTK_VDEC_OUTPUT_NOT_GENERATED))
            goto fail;
        if (d->status.ReplayInput) {
            /* DXVA consumes the picture at EndFrame. The assembled H.264
             * and HEVC streams request no reordering. An older display
             * entry would refer to a different application's texture. */
            if (d->status.NextFrame != MTK_VDEC_NO_FRAME)
                goto fail;
            if (changed & MTK_VDEC_RES_CHANGE) {
                failed = "MediaTek resolution change drain";
                result = send(d, IOCTL_MTK_VDEC_RESET, &drain, sizeof(drain));
                if (result || au->refs || !d->status.ReplayInput || d->status.NextFrame != MTK_VDEC_NO_FRAME)
                    goto fail;
                d->known = 0;
            }
            continue;
        }

        failed = "MediaTek decoder COPY";
        result = copy_frame(d, in.Frame, out);
        if (result)
            goto fail;
        /* The copied texture and the firmware reference have independent
         * storage. Keep the index for reference checks on the next frame. */
        d->state.frames.of[au->surface] = (uint8_t)in.Frame;
        d->known |= 1u << au->surface;
        return 0;
    }
fail:
    d->failed = 1;
    return error(err, errlen, failed, result);
}

static int want_stream(MtkVdecClient *d)
{
    if (!d->failed && !d->stream)
        d->stream = (uint8_t *)malloc(MAX_ACCESS_UNIT);
    return d->stream != NULL && !d->failed;
}

int mtk_vdec_client_h264(MtkVdecClient *d, const V383_DXVA_PicParams_H264 *pp,
                         const V383_DXVA_Qmatrix_H264 *qm, const uint8_t *slices, unsigned size,
                         vdec_picture *out, char *err, size_t errlen)
{
    MtkVdecAu au;
    int result;

    if (!d || d->codec != VDEC_CODEC_H264 || !pp || !slices || !size || !want_stream(d))
        return error(err, errlen, "MediaTek H.264 input", 0);
    result = mtk_vdec_h264_au(&d->state, pp, qm, d->width, d->height, slices, size, d->stream,
                             MAX_ACCESS_UNIT, &au);
    if (result)
        return error(err, errlen, "MediaTek H.264 access unit", result);
    result = mtk_vdec_client_submit(d, &au, d->stream, out, err, errlen);
    if (result)
        d->failed = 1;
    return result;
}

int mtk_vdec_client_hevc(MtkVdecClient *d, const V383_DXVA_PicParams_HEVC *pp,
                         const V383_DXVA_Qmatrix_HEVC *qm, const uint8_t *slices, unsigned size,
                         vdec_picture *out, char *err, size_t errlen)
{
    MtkVdecAu au;
    int result;

    if (!d || d->codec != VDEC_CODEC_HEVC || !pp || !slices || !size || !want_stream(d))
        return error(err, errlen, "MediaTek HEVC input", 0);
    result = mtk_vdec_hevc_au(&d->state, pp, qm, d->width, d->height, slices, size, d->stream,
                             MAX_ACCESS_UNIT, &au);
    if (result)
        return error(err, errlen, "MediaTek HEVC access unit", result);
    result = mtk_vdec_client_submit(d, &au, d->stream, out, err, errlen);
    if (result)
        d->failed = 1;
    return result;
}
