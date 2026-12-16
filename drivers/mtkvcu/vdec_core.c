// SPDX-License-Identifier: GPL-2.0
/*
 * The decoder's AP side with no operating system in it; see vdec_core.h.
 * The rules are vdec_vcu_if.c's and vdec_common_if.c's: the instance id is
 * the message's ap_inst_addr, the daemon's last answer is the send's
 * result, the AP writes the bitstream and frame buffer into the VSI before
 * AP_IPIMSG_DEC_START and reads vdec_changed_info after it.
 */
#include "vdec_core.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define ZERO(p, n) RtlZeroMemory(p, n)
#define COPY(d, s, n) RtlCopyMemory(d, s, n)
#else
void *memcpy(void *d, const void *s, __SIZE_TYPE__ n);
void *memset(void *d, int c, __SIZE_TYPE__ n);
#define ZERO(p, n) memset(p, 0, n)
#define COPY(d, s, n) memcpy(d, s, n)
#endif

#define NO_INDEX 0xFFu

static struct vdec_inst *find(struct vdec_core *d, uint64_t id)
{
	unsigned k;

	for (k = 0; k < VDEC_CORE_INSTS; k++)
		if (d->inst[k] && d->inst[k]->id == id)
			return d->inst[k];
	return 0;
}

/* VCU_IPIMSG_DEC_GET_FRAME_BUFFER (INPUT_DRIVEN_CB_FRM): the frame of the
 * decode in progress, once. */
static void give_frame(struct vdec_inst *in)
{
	struct vdec_vsi *v = in->vsi;
	unsigned p;

	v->dec.vdec_fb_va = 0;
	v->dec.index = NO_INDEX;
	if (!in->have_next)
		return;
	v->dec.vdec_fb_va = (uint64_t)in->next.index + 1;
	v->dec.index = in->next.index;
	for (p = 0; p < in->planes; p++)
		v->dec.fb_dma[p] = in->next.dma[p];
	v->general_buf_fd = -1;
	v->general_buf_size = 0;
	in->have_next = 0;
}

static int response_to(uint32_t command, uint32_t reply)
{
	switch (command) {
	case AP_IPIMSG_DEC_INIT:
		return reply == VCU_IPIMSG_DEC_INIT_DONE;
	case AP_IPIMSG_DEC_START:
		return reply == VCU_IPIMSG_DEC_START_DONE || reply == VCU_IPIMSG_DEC_DONE;
	case AP_IPIMSG_DEC_DEINIT:
		return reply == VCU_IPIMSG_DEC_DEINIT_DONE;
	case AP_IPIMSG_DEC_RESET:
		return reply == VCU_IPIMSG_DEC_RESET_DONE;
	case AP_IPIMSG_DEC_SET_PARAM:
		return reply == VCU_IPIMSG_DEC_SET_PARAM_DONE;
	case AP_IPIMSG_DEC_FRAME_BUFFER:
		return reply == VCU_IPIMSG_DEC_DONE || reply == VCU_IPIMSG_DEC_SET_PARAM_DONE;
	default:
		return 0;
	}
}

/* Returns 0 to acknowledge (an answer to the AP's message), 1 for a request
 * answered in the message itself, as vcu_dec_ipi_handler. */
static int handler(void *data, unsigned len, void *priv)
{
	struct vdec_core *d = priv;
	struct vdec_vcu_ipi_ack *m = data;
	struct vdec_inst *in;
	int ack = 0, ret = 0, r;
	unsigned hw;

	if (len < sizeof(struct vdec_msg_head) || !m->h.ap_inst_addr)
		return VCU_E_INVAL;
	/* The instance stays while it is used here (drop waits); the table
	 * is not held across the waits for the hardware. */
	d->ops->lock(d->ctx);
	in = find(d, m->h.ap_inst_addr);
	if (in) {
		in->users++;
		ack = response_to(in->pending, m->h.msg_id);
	} else {
		d->orphans++;
	}
	d->ops->unlock(d->ctx);
	if (!in)
		return VCU_E_INVAL;
	/* An unrelated response must not wake the shared IPI ACK event. */
	if (m->h.msg_id >= VCU_IPIMSG_VDEC_ACK_BASE && m->h.msg_id < VCU_IPIMSG_VDEC_SEND_BASE && !ack) {
		in->bad++;
		ret = 1;
		goto done;
	}
	switch (m->h.msg_id) {
	case VCU_IPIMSG_DEC_CHECK_CODEC_ID:
		/* The daemon names the codec it found and whether it is the
		 * secure path; neither may differ from what was opened. */
		if (m->id == (int32_t)in->codec && m->h.status == 0) {
			m->h.status = 0;
		} else {
			m->h.status = -1;
			in->codec_refused++;
		}
		ret = 1;
		break;
	case VCU_IPIMSG_DEC_WAITISR:
		hw = (unsigned)m->h.status;
		d->irq_waits++;
		m->h.status = d->ops->wait_irq && hw < MTK_VDEC_HW_NUM ? d->ops->wait_irq(d->ctx, in->id, hw, VDEC_IRQ_TIMEOUT_MS) : -1;
		if (m->h.status)
			d->irq_timeouts++;
		ret = 1;
		break;
	default:
		if (m->h.status != 0)
			break;	/* a failed answer: acknowledged, the send fails */
		switch (m->h.msg_id) {
		case VCU_IPIMSG_DEC_INIT_DONE: {
			const struct vdec_vcu_ipi_init_ack *a = data;

			if (len < sizeof(*a)) {
				m->h.status = VCU_E_INVAL;
				break;
			}
			in->vcu_inst = a->vcu_inst_addr;
			in->vsi = vcu_core_dm_addr(d->vcu, a->vcu_inst_addr, sizeof(struct vdec_vsi));
			if (!in->vsi)
				m->h.status = VCU_E_FAULT;
			break;
		}
		case VCU_IPIMSG_DEC_DEINIT_DONE:
		case VCU_IPIMSG_DEC_START_DONE:
		case VCU_IPIMSG_DEC_DONE:
		case VCU_IPIMSG_DEC_RESET_DONE:
		case VCU_IPIMSG_DEC_SET_PARAM_DONE:
		case VCU_IPIMSG_DEC_QUERY_CAP_DONE:
		case VCU_IPIMSG_DEC_SLICE_DONE_ISR:
			break;
		case VCU_IPIMSG_DEC_LOCK_LAT:
		case VCU_IPIMSG_DEC_LOCK_CORE:
			hw = m->h.msg_id == VCU_IPIMSG_DEC_LOCK_LAT ? MTK_VDEC_LAT : MTK_VDEC_CORE;
			r = d->ops->hw_lock && d->ops->hw_unlock ?
				d->ops->hw_lock(d->ctx, in->id, hw, hw == MTK_VDEC_CORE && m->payload) : VCU_E_PERM;
			if (r) {
				m->h.status = r;
				d->lock_refused++;
			}
			ret = 1;
			break;
		case VCU_IPIMSG_DEC_UNLOCK_LAT:
		case VCU_IPIMSG_DEC_UNLOCK_CORE:
			hw = m->h.msg_id == VCU_IPIMSG_DEC_UNLOCK_LAT ? MTK_VDEC_LAT : MTK_VDEC_CORE;
			m->h.status = d->ops->hw_unlock ?
				d->ops->hw_unlock(d->ctx, in->id, hw, hw == MTK_VDEC_CORE && m->payload) : VCU_E_PERM;
			ret = 1;
			break;
		case VCU_IPIMSG_DEC_GET_FRAME_BUFFER:
			if (in->vsi && in->vsi->input_driven == INPUT_DRIVEN_CB_FRM)
				give_frame(in);
			else
				in->bad++;
			ret = 1;
			break;
		case VCU_IPIMSG_DEC_PUT_FRAME_BUFFER:
			/* Frames are on the lists; the caller takes them after
			 * the decode. */
			in->puts++;
			ret = 1;
			break;
		default:
			in->bad++;
			ret = 1;
			break;
		}
	}
done:
	d->ops->lock(d->ctx);
	if (!ret && ack && in->pending) {
		in->failure = m->h.status;
		in->pending = 0;
	} else {
		ret = 1;
	}
	in->users--;
	d->ops->unlock(d->ctx);
	return ret;
}

void vdec_core_init(struct vdec_core *d, struct vcu_core *vcu, const struct vdec_core_ops *ops, void *ctx)
{
	ZERO(d, sizeof(*d));
	d->vcu = vcu;
	d->ops = ops;
	d->ctx = ctx;
	vcu_core_register(vcu, IPI_VDEC_COMMON, handler, d);
	vcu_core_register(vcu, IPI_VDEC_RESOURCE, handler, d);
}

/* vcodec_vcu_send_msg: the send's own failure, else the daemon's answer. */
static int send(struct vdec_inst *in, int ipi, const void *msg, unsigned len, int64_t timeout_ms)
{
	struct vdec_core *d = in->core;
	int r;

	d->ops->lock(d->ctx);
	in->failure = 0;
	COPY(&in->pending, msg, sizeof(in->pending));
	d->ops->unlock(d->ctx);
	r = vcu_core_send(d->vcu, ipi, msg, len, timeout_ms);
	d->ops->lock(d->ctx);
	in->pending = 0;
	if (!r && in->failure)
		r = VDEC_E_DECODE;
	d->ops->unlock(d->ctx);
	return r;
}

static void drop(struct vdec_inst *in)
{
	struct vdec_core *d = in->core;
	unsigned k;

	d->ops->lock(d->ctx);
	for (k = 0; k < VDEC_CORE_INSTS; k++)
		if (d->inst[k] == in)
			d->inst[k] = 0;
	while (in->users) {
		d->ops->unlock(d->ctx);
		d->ops->pause(d->ctx);
		d->ops->lock(d->ctx);
	}
	d->ops->unlock(d->ctx);
}

int vdec_inst_open(struct vdec_core *d, struct vdec_inst *in, uint32_t codec, uint32_t planes, int64_t timeout_ms)
{
	struct vdec_ap_ipi_init msg;
	unsigned k, slot = VDEC_CORE_INSTS;
	int r;

	if (!codec || planes < 1 || planes > 2)
		return VCU_E_INVAL;
	ZERO(in, sizeof(*in));
	in->core = d;
	in->codec = codec;
	in->planes = planes;
	d->ops->lock(d->ctx);
	for (k = 0; k < VDEC_CORE_INSTS; k++)
		if (!d->inst[k] && slot == VDEC_CORE_INSTS)
			slot = k;
	if (slot == VDEC_CORE_INSTS) {
		d->ops->unlock(d->ctx);
		return VCU_E_PERM;
	}
	/* Ids are never 0 and never one in use. */
	do {
		d->next_id = d->next_id >= 0x7FFFFFFFu ? 1 : d->next_id + 1;
	} while (find(d, d->next_id));
	in->id = d->next_id;
	d->inst[slot] = in;
	d->ops->unlock(d->ctx);

	ZERO(&msg, sizeof(msg));
	msg.h.msg_id = AP_IPIMSG_DEC_INIT;
	msg.h.ctx_id = in->id;
	msg.h.ap_inst_addr = in->id;
	r = send(in, IPI_VDEC_COMMON, &msg, sizeof(msg), timeout_ms);
	if (!r && !in->vsi)
		r = VDEC_E_DECODE;
	if (r) {
		drop(in);
		return r;
	}
	in->vsi->dec.fb_num_planes = planes;	/* SET_PARAM_FB_NUM_PLANES */
	in->vsi->ipi_blocked = 0;
	return 0;
}

static int cmd(struct vdec_inst *in, uint32_t msg_id, uint32_t drain, int64_t timeout_ms)
{
	struct vdec_ap_ipi_cmd msg;

	ZERO(&msg, sizeof(msg));
	msg.msg_id = msg_id;
	msg.ctx_id = in->id;
	msg.vcu_inst_addr = in->vcu_inst;
	msg.drain_type = drain;
	return send(in, IPI_VDEC_COMMON, &msg, sizeof(msg), timeout_ms);
}

void vdec_inst_forget(struct vdec_inst *in)
{
	drop(in);
	in->vsi = 0;
}

int vdec_inst_close(struct vdec_inst *in, int64_t timeout_ms)
{
	int r = cmd(in, AP_IPIMSG_DEC_DEINIT, 0, timeout_ms);

	vdec_inst_forget(in);
	return r;
}

int vdec_inst_reset(struct vdec_inst *in, uint32_t type, int64_t timeout_ms)
{
	if (!in->vsi || type > VDEC_DRAIN_EOS)
		return VCU_E_INVAL;
	/* vdec_flush: a reset with no bitstream flushes both queues. */
	in->vsi->flush_type = 3;	/* FLUSH_BITSTREAM | FLUSH_FRAME */
	return cmd(in, AP_IPIMSG_DEC_RESET, type, timeout_ms);
}

int vdec_inst_set_param(struct vdec_inst *in, uint32_t id, const uint32_t *data, unsigned n, int64_t timeout_ms)
{
	struct vdec_ap_ipi_set_param msg;
	unsigned k;

	if (!in->vsi || n > 10)
		return VCU_E_INVAL;
	ZERO(&msg, sizeof(msg));
	msg.msg_id = AP_IPIMSG_DEC_SET_PARAM;
	msg.ctx_id = in->id;
	msg.vcu_inst_addr = in->vcu_inst;
	msg.id = id;
	for (k = 0; k < n; k++)
		msg.data[k] = data[k];
	return send(in, IPI_VDEC_COMMON, &msg, sizeof(msg), timeout_ms);
}

/* put_fb_to_free: the AP gives a frame the decoder did not take back. */
static void put_free(struct vdec_inst *in, uint32_t index)
{
	struct ring_fb_list *l = &in->vsi->list_free;
	uint32_t w = l->write_idx;

	if (l->count >= DEC_MAX_FB_NUM || w >= DEC_MAX_FB_NUM) {
		in->bad++;
		return;
	}
	ZERO(&l->fb_list[w], sizeof(l->fb_list[w]));
	l->fb_list[w].vdec_fb_va = (uint64_t)index + 1;
	l->write_idx = w == DEC_MAX_FB_NUM - 1 ? 0 : w + 1;
	l->count++;
}

/* vcu_dec_set_frame_buffer (INPUT_DRIVEN_PUT_FRM): the frame goes to the
 * decoder before the bitstream, on IPI_VDEC_RESOURCE. */
static int put_frame(struct vdec_inst *in, const struct vdec_frame *fb, int64_t timeout_ms)
{
	struct vdec_ap_ipi_set_param msg;
	struct vdec_ipi_fb f;

	ZERO(&msg, sizeof(msg));
	ZERO(&f, sizeof(f));
	msg.msg_id = AP_IPIMSG_DEC_FRAME_BUFFER;
	msg.ctx_id = in->id;
	msg.vcu_inst_addr = in->vcu_inst;
	f.vdec_fb_va = (uint64_t)fb->index + 1;
	f.y_fb_dma = fb->dma[0];
	f.c_fb_dma = in->planes > 1 ? fb->dma[1] : 0;
	f.dma_general_addr = (uint64_t)-1;
	f.reserved = fb->index;
	COPY(msg.data, &f, sizeof(f));
	return send(in, IPI_VDEC_RESOURCE, &msg, sizeof(msg), timeout_ms);
}

int vdec_inst_decode(struct vdec_inst *in, const struct vdec_bs *bs, const struct vdec_frame *fb, uint32_t *changed,
		     int64_t timeout_ms)
{
	struct vdec_vsi *v = in->vsi;
	struct vdec_ap_ipi_dec_start msg;
	uint8_t input;
	unsigned p;
	int r;

	*changed = 0;
	if (!v || !bs || bs->index >= DEC_MAX_BS_NUM || !bs->bytes || bs->bytes > bs->capacity ||
	    (fb && fb->index >= DEC_MAX_FB_NUM))
		return VCU_E_INVAL;
	input = v->input_driven;
	if (fb && input == INPUT_DRIVEN_PUT_FRM) {
		r = put_frame(in, fb, timeout_ms);
		if (r)
			return r;
	}
	v->dec.vdec_bs_va = (uint64_t)bs->index + 1;
	v->dec.bs_dma = bs->dma;
	if (!fb || input == NON_INPUT_DRIVEN) {
		v->dec.vdec_fb_va = 0;
		v->dec.index = NO_INDEX;
	}
	in->have_next = 0;
	if (fb) {
		for (p = 0; p < in->planes; p++)
			v->dec.fb_dma[p] = fb->dma[p];
		v->dec.vdec_fb_va = (uint64_t)fb->index + 1;
		v->dec.index = fb->index;
		v->general_buf_fd = -1;
		v->general_buf_size = 0;
		v->meta_buf_fd = -1;
		v->meta_buf_size = 0;
		if (input == INPUT_DRIVEN_CB_FRM) {
			in->next = *fb;
			in->have_next = 1;
		}
	}
	v->dec_params.queued_frame_buf_count = fb ? 1 : 0;
	v->dec.timestamp = in->decodes++;
	ZERO(v->hdr10plus_buf, sizeof(v->hdr10plus_buf));

	ZERO(&msg, sizeof(msg));
	msg.msg_id = AP_IPIMSG_DEC_START;
	msg.ctx_id = in->id;
	msg.vcu_inst_addr = in->vcu_inst;
	msg.data[0] = bs->bytes;
	msg.data[1] = bs->capacity;
	msg.data[2] = bs->flags;
	r = send(in, IPI_VDEC_COMMON, &msg, sizeof(msg), timeout_ms);
	in->have_next = 0;
	*changed = v->dec.vdec_changed_info;
	/* An unacknowledged request may still own the buffers. */
	if (fb && !in->firmware_releases &&
	    (r == VDEC_E_DECODE || (!r && (*changed & (VDEC_HW_NOT_SUPPORT | VDEC_NEED_SEQ_HEADER)))))
		put_free(in, fb->index);
	return r;
}

int vdec_inst_take(struct vdec_inst *in, int disp, struct vdec_fb_entry *e)
{
	struct ring_fb_list *l;
	uint32_t rd, n, i;

	if (!in->vsi)
		return 0;
	l = disp ? &in->vsi->list_disp : &in->vsi->list_free;
	for (i = 0; i < DEC_MAX_FB_NUM; ++i) {
		rd = l->read_idx;
		n = l->count;
		if (!n)
			return 0;
		if (rd >= DEC_MAX_FB_NUM || n > DEC_MAX_FB_NUM) {
			/* vdec_get_fb puts the indexes back in range and
			 * counts again; nothing listed can be trusted then. */
			l->read_idx = l->write_idx = 0;
			l->count = 0;
			in->bad++;
			return 0;
		}
		COPY(e, &l->fb_list[rd], sizeof(*e));
		l->read_idx = rd == DEC_MAX_FB_NUM - 1 ? 0 : rd + 1;
		l->count = n - 1;
		if (e->vdec_fb_va && e->vdec_fb_va <= DEC_MAX_FB_NUM)
			return 1;
		in->bad++;
	}
	return 0;
}

int vdec_inst_take_bs(struct vdec_inst *in, uint32_t *index)
{
	struct ring_bs_list *l;
	uint32_t rd, n, i;
	uint64_t id;

	if (!in->vsi)
		return 0;
	l = &in->vsi->list_free_bs;
	for (i = 0; i < DEC_MAX_BS_NUM; ++i) {
		rd = l->read_idx;
		n = l->count;
		if (!n)
			return 0;
		if (rd >= DEC_MAX_BS_NUM || n > DEC_MAX_BS_NUM) {
			l->read_idx = l->write_idx = 0;
			l->count = 0;
			in->bad++;
			return 0;
		}
		id = l->vdec_bs_va_list[rd];
		l->read_idx = (rd + 1) % DEC_MAX_BS_NUM;
		l->count = n - 1;
		if (id && id <= DEC_MAX_BS_NUM) {
			*index = (uint32_t)id - 1;
			return 1;
		}
		in->bad++;
	}
	return 0;
}

int vdec_queue_collect(struct vdec_inst *in, struct vdec_queue *q)
{
	struct vdec_fb_entry e;
	uint32_t i, index, bad = in->bad;
	uint64_t mask;

	for (i = 0; i < DEC_MAX_BS_NUM && vdec_inst_take_bs(in, &index); ++i) {
		mask = 1ull << index;
		if (!(q->bitstreams & mask))
			++in->bad;
		q->bitstreams &= ~mask;
	}
	for (i = 0; i < DEC_MAX_FB_NUM && vdec_inst_take(in, 1, &e); ++i) {
		if (e.flags & VDEC_FB_NO_GENERATED)
			continue;
		index = (uint32_t)e.vdec_fb_va - 1;
		if (!(q->held & (1ull << index)) || q->count == DEC_MAX_FB_NUM) {
			++in->bad;
			continue;
		}
		q->display[(q->head + q->count) % DEC_MAX_FB_NUM] = e;
		++q->count;
		++q->ready[index];
	}
	for (i = 0; i < DEC_MAX_FB_NUM && vdec_inst_take(in, 0, &e); ++i) {
		mask = 1ull << (e.vdec_fb_va - 1);
		if (!(q->held & mask))
			++in->bad;
		q->held &= ~mask;
	}
	return in->bad != bad ? VCU_E_FAULT : 0;
}

const struct vdec_fb_entry *vdec_queue_peek(const struct vdec_queue *q)
{
	return q->count ? &q->display[q->head] : 0;
}

void vdec_queue_pop(struct vdec_queue *q)
{
	const struct vdec_fb_entry *e = vdec_queue_peek(q);

	if (!e)
		return;
	--q->ready[e->vdec_fb_va - 1];
	q->head = (q->head + 1) % DEC_MAX_FB_NUM;
	--q->count;
}

int vdec_inst_pic(struct vdec_inst *in, struct vdec_pic_info *pic, struct vdec_rect *crop, uint32_t *dpb)
{
	if (!in->vsi)
		return VCU_E_INVAL;
	if (pic)
		COPY(pic, &in->vsi->pic, sizeof(*pic));
	if (crop)
		COPY(crop, &in->vsi->crop, sizeof(*crop));
	if (dpb)
		*dpb = in->vsi->dec.dpb_sz;
	return 0;
}
