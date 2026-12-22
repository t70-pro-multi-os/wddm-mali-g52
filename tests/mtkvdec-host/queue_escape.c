// SPDX-License-Identifier: GPL-2.0
/*
 * Portable checks for the MT6789 decode escape contract and the VSI queue.
 * This only constructs host memory; it does not open a device or submit work.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>


#include "../../video/vdpu383/vdpu383_ioctl.h"
#include "../../video/vdec_kmd.h"
#include "../../video/mtk/mtk_vdec_kmd.h"
#include "../../drivers/mtkvcu/vdec_core.h"

static unsigned checks;
static unsigned failures;

#define CHECK(expr) do { \
    ++checks; \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++failures; \
    } \
} while (0)

typedef struct {
    unsigned ioctl;
    unsigned in_size;
    unsigned out_size;
} CALL_CASE;

static void check_call(const CALL_CASE *c)
{
    VDEC_KMD_CALL call;
    unsigned in_size = 0xaaaaaaaa, out_size = 0xbbbbbbbb;

    CHECK(mtk_vdec_kmd_sizes(c->ioctl, &in_size, &out_size) == 1);
    CHECK(in_size == c->in_size);
    CHECK(out_size == c->out_size);

    memset(&call, 0, sizeof(call));
    call.Code = MW_ESCAPE_VDEC_CALL;
    call.Version = VDEC_KMD_VERSION;
    call.Ioctl = c->ioctl;
    call.InSize = c->in_size;
    call.OutSize = c->out_size;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_OK);
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 0) == VDEC_KMD_E_DEVICE);
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call) - 1, 1) == VDEC_KMD_E_SIZE);

    if (c->in_size != 0)
        --call.InSize;
    else
        --call.OutSize;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_E_LENGTH);

    call.InSize = c->in_size;
    call.OutSize = c->out_size;
    if (c->in_size != 0)
        ++call.InSize;
    else
        ++call.OutSize;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_E_LENGTH);

    call.Code = 0;
    call.InSize = c->in_size;
    call.OutSize = c->out_size;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_E_SIZE);

    call.Code = MW_ESCAPE_VDEC_CALL;
    call.Version++;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_E_VERSION);
}

static void test_escape_gate(void)
{
    static const CALL_CASE calls[] = {
        { IOCTL_MTK_VDEC_QUERY,  0,                         sizeof(MTK_VDEC_QUERY_OUT) },
        { IOCTL_MTK_VDEC_OPEN,   sizeof(MTK_VDEC_OPEN_IN),   0 },
        { IOCTL_MTK_VDEC_SUBMIT, sizeof(MTK_VDEC_SUBMIT_IN), sizeof(MTK_VDEC_STATUS_OUT) },
        { IOCTL_MTK_VDEC_STATUS, 0,                         sizeof(MTK_VDEC_STATUS_OUT) },
        { IOCTL_MTK_VDEC_COPY,   sizeof(MTK_VDEC_COPY_IN),   sizeof(MTK_VDEC_COPY_OUT) },
        { IOCTL_MTK_VDEC_RESET,  sizeof(MTK_VDEC_RESET_IN),  sizeof(MTK_VDEC_STATUS_OUT) },
    };
    const MTK_VDEC_QUERY_OUT caps = { .MaxWidth = { 2560 }, .MaxHeight = { 1440 } };
    VDEC_KMD_CALL call = {0};

    CHECK(mtk_vdec_fits(&caps, 0, 2560, 1440) && mtk_vdec_fits(&caps, 0, 1440, 2560) &&
          mtk_vdec_fits(&caps, 0, 1080, 1920));
    CHECK(!mtk_vdec_fits(&caps, 0, 2560, 1456) && !mtk_vdec_fits(&caps, 0, 1456, 2560) &&
          !mtk_vdec_fits(&caps, 0, 2560, 2560) && !mtk_vdec_fits(&caps, 1, 16, 16));
    CHECK(sizeof(MTK_VDEC_QUERY_OUT) == 32);
    CHECK(MTK_VDEC_ABI_VERSION == 2u);
    CHECK(MTK_VDEC_CAP_H264 == (1u << 0));
    CHECK(MTK_VDEC_CAP_HEVC == (1u << 1));
    CHECK(MTK_VDEC_CAP_VP9 == (1u << 2));
    CHECK(MTK_VDEC_CODEC_H264 == 1u && MTK_VDEC_CODEC_HEVC == 2u && MTK_VDEC_CODEC_VP9 == 5u);
    CHECK(MTK_VDEC_RES_CHANGE == (1u << 0));
    CHECK(MTK_VDEC_HW_NOT_SUPPORT == (1u << 2));
    CHECK(MTK_VDEC_NEED_SEQ_HEADER == (1u << 3));
    CHECK(MTK_VDEC_NEED_MORE_OUTPUT_BUF == (1u << 4));
    CHECK(MTK_VDEC_OUTPUT_NOT_GENERATED == (1u << 6));
    CHECK(offsetof(MTK_VDEC_QUERY_OUT, MaxWidth) == 8);
    CHECK(offsetof(MTK_VDEC_QUERY_OUT, MaxHeight) == 20);
    CHECK(sizeof(MTK_VDEC_OPEN_IN) == 32);
    CHECK(sizeof(MTK_VDEC_SUBMIT_IN) == 24);
    CHECK(sizeof(MTK_VDEC_STATUS_OUT) == 136);
    CHECK(offsetof(MTK_VDEC_STATUS_OUT, ReplayInput) == 16);
    CHECK(offsetof(MTK_VDEC_STATUS_OUT, Reserved) == 20);
    CHECK(offsetof(MTK_VDEC_STATUS_OUT, Layout) == 24);
    CHECK(offsetof(MTK_VDEC_STATUS_OUT, NextLayout) == 80);
    CHECK(sizeof(MTK_VDEC_COPY_IN) == 32);
    CHECK(sizeof(MTK_VDEC_COPY_OUT) == 72);
    CHECK(sizeof(MTK_VDEC_RESET_IN) == 8);

    for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i)
        check_call(&calls[i]);

    call.Code = MW_ESCAPE_VDEC_CALL;
    call.Version = VDEC_KMD_VERSION;
    call.Ioctl = VDEC_KMD_PROBE;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 0) == VDEC_KMD_OK);

    call.Ioctl = 0xdeadbeefu;
    CHECK(mtk_vdec_kmd_check(&call, sizeof(call), 1) == VDEC_KMD_E_CALL);
}

static int push_bs(struct ring_bs_list *list, uint64_t id)
{
    unsigned at;

    if (list->write_idx >= DEC_MAX_BS_NUM || list->count >= DEC_MAX_BS_NUM)
        return -1;
    at = list->write_idx;
    list->vdec_bs_va_list[at] = id;
    list->write_idx = (at + 1) % DEC_MAX_BS_NUM;
    ++list->count;
    return 0;
}

static int push_fb(struct ring_fb_list *list, uint64_t id, uint64_t timestamp, uint32_t flags)
{
    unsigned at;

    if (list->write_idx >= DEC_MAX_FB_NUM || list->count >= DEC_MAX_FB_NUM)
        return -1;
    at = list->write_idx;
    memset(&list->fb_list[at], 0, sizeof(list->fb_list[at]));
    list->fb_list[at].vdec_fb_va = id;
    list->fb_list[at].timestamp = timestamp;
    list->fb_list[at].flags = flags;
    list->write_idx = (at + 1) % DEC_MAX_FB_NUM;
    ++list->count;
    return 0;
}

static void test_queue_order_and_ownership(void)
{
    struct vdec_vsi vsi = {0};
    struct vdec_inst inst = { .vsi = &vsi };
    struct vdec_queue q = {0};
    const struct vdec_fb_entry *e;

    /* IDs in the VSI are index + 1. The bitstream release is independent
     * of frame release; display entries can outlive a released frame. */
    q.bitstreams = 1ull << 5;
    q.held = (1ull << 1) | (1ull << 2);
    CHECK(push_bs(&vsi.list_free_bs, 6) == 0);
    CHECK(push_fb(&vsi.list_disp, 2, 101, 0) == 0);
    CHECK(push_fb(&vsi.list_disp, 3, 102, 0) == 0);
    CHECK(push_fb(&vsi.list_disp, 2, 103, 0) == 0);
    CHECK(push_fb(&vsi.list_disp, 4, 104, VDEC_FB_NO_GENERATED) == 0);
    CHECK(push_fb(&vsi.list_free, 2, 0, 0) == 0);

    CHECK(vdec_queue_collect(&inst, &q) == 0);
    CHECK(inst.bad == 0);
    CHECK(q.bitstreams == 0);
    CHECK(q.held == (1ull << 2));
    CHECK(q.count == 3);
    CHECK(q.ready[1] == 2);
    CHECK(q.ready[2] == 1);
    CHECK(q.ready[3] == 0); /* NO_GENERATED is consumed, never queued. */

    e = vdec_queue_peek(&q);
    CHECK(e != NULL && e->vdec_fb_va == 2 && e->timestamp == 101);
    CHECK(vdec_queue_peek(&q)->timestamp == 101);
    vdec_queue_pop(&q);
    CHECK(q.count == 2 && q.ready[1] == 1);
    CHECK(vdec_queue_peek(&q)->vdec_fb_va == 3);
    CHECK(vdec_queue_peek(&q)->timestamp == 102);
    vdec_queue_pop(&q);
    CHECK(q.count == 1 && q.ready[1] == 1 && q.ready[2] == 0);
    CHECK(vdec_queue_peek(&q)->vdec_fb_va == 2);
    CHECK(vdec_queue_peek(&q)->timestamp == 103);
    vdec_queue_pop(&q);
    CHECK(q.count == 0 && q.ready[1] == 0 && q.ready[2] == 0);
    CHECK(q.held == (1ull << 2)); /* display consumption does not release DPB ownership. */
    CHECK(vdec_queue_peek(&q) == NULL);
    vdec_queue_pop(&q);
    CHECK(q.count == 0);
}

static void test_queue_malformed_ids(void)
{
    struct vdec_vsi vsi = {0};
    struct vdec_inst inst = { .vsi = &vsi };
    struct vdec_queue q = {0};

    CHECK(push_bs(&vsi.list_free_bs, 0) == 0);
    CHECK(push_fb(&vsi.list_disp, 0, 1, 0) == 0);
    CHECK(push_fb(&vsi.list_disp, DEC_MAX_FB_NUM + 1, 2, 0) == 0);
    CHECK(vdec_queue_collect(&inst, &q) == VCU_E_FAULT);
    CHECK(inst.bad == 3);
    CHECK(q.count == 0);
    CHECK(vsi.list_free_bs.count == 0);
    CHECK(vsi.list_disp.count == 0);

    memset(&vsi, 0, sizeof(vsi));
    memset(&inst, 0, sizeof(inst));
    memset(&q, 0, sizeof(q));
    inst.vsi = &vsi;
    vsi.list_disp.read_idx = DEC_MAX_FB_NUM;
    vsi.list_disp.write_idx = 1;
    vsi.list_disp.count = 1;
    CHECK(vdec_queue_collect(&inst, &q) == VCU_E_FAULT);
    CHECK(inst.bad == 1);
    CHECK(vsi.list_disp.read_idx == 0 && vsi.list_disp.write_idx == 0 && vsi.list_disp.count == 0);
}

struct fake_clock {
    int64_t now;
    unsigned waits;
};

static int64_t fake_now_ms(void *ctx)
{
    return ((struct fake_clock *)ctx)->now;
}

static int fake_wait(void *ctx, unsigned slot, volatile uint32_t *word, uint32_t val, int64_t timeout_ms)
{
    struct fake_clock *clock = ctx;

    (void)slot;
    (void)word;
    (void)val;
    ++clock->waits;
    if (timeout_ms > 0)
        clock->now += timeout_ms;
    return VCU_E_TIMEDOUT;
}

static void fake_wake(void *ctx, unsigned slot)
{
    (void)ctx;
    (void)slot;
}

static void fake_lock(void *ctx, unsigned inst)
{
    (void)ctx;
    (void)inst;
}

static void fake_unlock(void *ctx, unsigned inst)
{
    (void)ctx;
    (void)inst;
}

static void fake_decoder_lock(void *ctx)
{
    (void)ctx;
}

static void fake_decoder_unlock(void *ctx)
{
    (void)ctx;
}

static void fake_decoder_pause(void *ctx)
{
    (void)ctx;
}

static void test_timeout_does_not_synthesize_free(void)
{
    static const struct vcu_core_ops ops = {
        .now_ms = fake_now_ms,
        .wait = fake_wait,
        .wake = fake_wake,
        .lock = fake_lock,
        .unlock = fake_unlock,
    };
    static const struct vdec_core_ops decoder_ops = {
        .lock = fake_decoder_lock,
        .unlock = fake_decoder_unlock,
        .pause = fake_decoder_pause,
    };
    struct fake_clock clock = { .now = 10 };
    struct vcu_core vcu;
    struct vdec_core core = {0};
    struct vdec_inst inst = {0};
    struct vdec_vsi vsi = {0};
    struct vdec_bs bs = { .index = 4, .capacity = 16, .bytes = 8 };
    struct vdec_frame fb = { .index = 7 };
    uint32_t changed = 0;
    int r;

    vcu_core_init(&vcu, &ops, &clock);
    vcu.run_seen = 1; /* model an already-live daemon; no device is opened. */
    core.vcu = &vcu;
    core.ops = &decoder_ops;
    inst.core = &core;
    inst.id = 3;
    inst.codec = VDEC_H264;
    inst.planes = 2;
    inst.vcu_inst = 0x1000;
    inst.vsi = &vsi;
    vsi.input_driven = NON_INPUT_DRIVEN;

    r = vdec_inst_decode(&inst, &bs, &fb, &changed, 3);
    CHECK(r == VCU_E_TIMEDOUT);
    CHECK(clock.waits == 1);
    CHECK(vcu.timeouts == 1);
    CHECK(changed == vsi.dec.vdec_changed_info);
    CHECK(vsi.list_free.count == 0);
    CHECK(vsi.list_free.write_idx == 0);

    {
        const unsigned slot = ipi_id_to_inst_id(IPI_VDEC_COMMON);
        const struct vdec_ap_ipi_dec_start *start =
            (const struct vdec_ap_ipi_dec_start *)vcu.user_obj[slot].share_buf;

        CHECK(vcu.user_obj[slot].id == IPI_VDEC_COMMON);
        CHECK(vcu.user_obj[slot].len == sizeof(*start));
        CHECK(start->msg_id == AP_IPIMSG_DEC_START);
        CHECK(start->data[0] == 8);  /* bytes */
        CHECK(start->data[1] == 16); /* allocation capacity */
    }
}

int main(void)
{
    test_escape_gate();
    test_queue_order_and_ownership();
    test_queue_malformed_ids();
    test_timeout_does_not_synthesize_free();

    if (failures) {
        fprintf(stderr, "%u/%u checks failed\n", failures, checks);
        return 1;
    }
    printf("portable queue/escape: %u checks passed\n", checks);
    return 0;
}
