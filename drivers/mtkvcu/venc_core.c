// SPDX-License-Identifier: GPL-2.0
/*
 * The encoder's AP side with no operating system in it; see venc_core.h.
 * The rules are venc_vcu_if.c's, venc_common_if.c's and mtk_enc_put_buf's:
 * the instance id is the message's ap_inst_addr, the daemon's last answer
 * is the send's result, the AP writes the buffers into the VSI before
 * AP_IPIMSG_ENC_ENCODE, and finished bitstreams are read off the VSI's
 * free list after a synchronous encode or when the daemon says so.
 */
#include "venc_core.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define ZERO(p, n) RtlZeroMemory(p, n)
#else
void *memset(void *d, int c, __SIZE_TYPE__ n);
#define ZERO(p, n) memset(p, 0, n)
#endif

#define BIT(i) (1ull << (i))

static struct venc_inst *find(struct venc_core *e, uint64_t id)
{
	unsigned k;

	for (k = 0; k < VENC_CORE_INSTS; k++)
		if (e->inst[k] && e->inst[k]->id == id)
			return e->inst[k];
	return 0;
}

/* venc_vcu_msg_size: the least each message the daemon sends must hold. */
static unsigned msg_size(uint32_t id)
{
	switch (id) {
	case VCU_IPIMSG_ENC_INIT_DONE:
		return sizeof(struct venc_vcu_ipi_msg_init);
	case VCU_IPIMSG_ENC_QUERY_CAP_DONE:
		return sizeof(struct venc_vcu_ipi_query_cap_ack);
	case VCU_IPIMSG_ENC_SET_PARAM_DONE:
		return sizeof(struct venc_vcu_ipi_msg_set_param);
	case VCU_IPIMSG_ENC_ENCODE_DONE:
		return sizeof(struct venc_vcu_ipi_msg_enc);
	case VCU_IPIMSG_ENC_DEINIT_DONE:
		return sizeof(struct venc_msg_head);
	case VCU_IPIMSG_ENC_WAIT_ISR:
		return sizeof(struct venc_vcu_ipi_msg_waitisr);
	case VCU_IPIMSG_ENC_GET_BS_BUFFER:
		return sizeof(struct venc_vcu_ipi_msg_get_bs);
	default:
		return sizeof(struct venc_vcu_ipi_msg_common);
	}
}

/* mtk_enc_put_buf: every finished bitstream on the VSI's free list onto
 * the instance's own, under the table's lock. An entry must name a
 * bitstream buffer the encoder has, with no more bytes than it holds, and
 * no frame or one the encoder has; the frame is back once its last slice
 * is. Indexes out of range empty the list, as venc_get_free_buffers. */
static void drain(struct venc_core *e, struct venc_inst *in)
{
	struct ring_input_list *l = &in->vsi->list_free;
	struct venc_done d;
	uint64_t bs, fb;
	int32_t rd, n;

	e->ops->lock(e->ctx);
	rd = l->read_idx;
	n = l->count;
	if (rd < 0 || rd >= VENC_MAX_FB_NUM || l->write_idx < 0 || l->write_idx >= VENC_MAX_FB_NUM || n < 0 ||
	    n > VENC_MAX_FB_NUM) {
		l->read_idx = l->write_idx = 0;
		l->count = 0;
		in->bad++;
		e->ops->unlock(e->ctx);
		return;
	}
	for (; n > 0; n--) {
		bs = l->venc_bs_va_list[rd];
		fb = l->venc_fb_va_list[rd];
		d.bytes = l->bs_size[rd];
		d.key = l->is_key_frm[rd] != 0;
		d.last = l->is_last_slice[rd] != 0;
		d.flags = l->flags[rd];
		rd = rd == VENC_MAX_FB_NUM - 1 ? 0 : rd + 1;
		/* One at a time, as the daemon may be adding more. */
		l->read_idx = rd;
		l->count--;
		if (!bs || bs > VENC_MAX_FB_NUM || !(in->bs_out & BIT(bs - 1)) || d.bytes > in->bs_size[bs - 1] ||
		    fb > VENC_MAX_FB_NUM || (fb && !(in->frames_out & BIT(fb - 1))) || in->done_n >= VENC_DONE_MAX) {
			in->bad++;
			continue;
		}
		d.bs = (uint32_t)bs - 1;
		d.frame = fb ? (uint32_t)fb - 1 : VENC_NONE;
		in->bs_out &= ~BIT(d.bs);
		if (fb && d.last)
			in->frames_out &= ~BIT(d.frame);
		in->done[(in->done_rd + in->done_n) % VENC_DONE_MAX] = d;
		in->done_n++;
	}
	e->ops->unlock(e->ctx);
}

/* handle_enc_get_bs_buf: the next bitstream buffer the AP gave, if any. */
static void give_bs(struct venc_core *e, struct venc_inst *in, struct venc_vcu_ipi_msg_get_bs *m)
{
	struct venc_bs b;
	unsigned k;

	e->ops->lock(e->ctx);
	if (!in->spares) {
		in->no_bs++;
		e->ops->unlock(e->ctx);
		m->h.status = VENC_IPI_MSG_STATUS_FAIL;
		m->bs_addr = 0;
		m->bs_size = 0;
		return;
	}
	b = in->spare[0];
	for (k = 1; k < in->spares; k++)
		in->spare[k - 1] = in->spare[k];
	in->spares--;
	in->bs_out |= BIT(b.index);
	in->bs_size[b.index] = b.size;
	e->ops->unlock(e->ctx);
	in->vsi->venc.venc_bs_va = (uint64_t)b.index + 1;
	in->vsi->venc.bs_addr = b.dma;
	in->vsi->venc.bs_dma = b.dma;
	m->bs_addr = b.dma;
	m->bs_size = b.size;
	m->h.status = VENC_IPI_MSG_STATUS_OK;
}

/* Returns 0 to acknowledge (an answer to the AP's message), 1 for a request
 * answered in the message itself, as vcu_enc_ipi_handler. */
static int handler(void *data, unsigned len, void *priv)
{
	struct venc_core *e = priv;
	struct venc_vcu_ipi_msg_common *m = data;
	struct venc_inst *in;
	uint32_t irq = 0;
	unsigned core;
	int ret = 0, r;

	if (len < sizeof(struct venc_msg_head) || len > SHARE_BUF_SIZE || len < msg_size(m->h.msg_id) ||
	    !m->h.ap_inst_addr)
		return VCU_E_INVAL;
	e->ops->lock(e->ctx);
	in = find(e, m->h.ap_inst_addr);
	if (in)
		in->users++;
	else
		e->orphans++;
	e->ops->unlock(e->ctx);
	if (!in)
		return VCU_E_INVAL;
	switch (m->h.msg_id) {
	case VCU_IPIMSG_ENC_INIT_DONE:
		if (!m->h.status) {
			const struct venc_vcu_ipi_msg_init *a = data;

			in->vcu_inst = a->vcu_inst_addr;
			in->vsi = vcu_core_dm_addr(e->vcu, a->vcu_inst_addr, sizeof(struct venc_vsi));
			if (!in->vsi)
				m->h.status = VENC_IPI_MSG_STATUS_FAIL;
		}
		break;
	case VCU_IPIMSG_ENC_SET_PARAM_DONE:
	case VCU_IPIMSG_ENC_DEINIT_DONE:
	case VCU_IPIMSG_ENC_QUERY_CAP_DONE:
		break;
	case VCU_IPIMSG_ENC_ENCODE_DONE: {
		const struct venc_vcu_ipi_msg_enc *a = data;

		in->state = a->state;
		in->bytes = a->bs_size;
		in->key = a->is_key_frm;
		break;
	}
	case VCU_IPIMSG_ENC_POWER_ON:
	case VCU_IPIMSG_ENC_POWER_OFF:
	case VCU_IPIMSG_ENC_WAIT_ISR:
		/* The daemon names the core in status. */
		core = (unsigned)m->h.status;
		if (core >= MTK_VENC_CORE_2) {
			in->bad++;
			ret = VCU_E_INVAL;
			break;
		}
		if (m->h.msg_id == VCU_IPIMSG_ENC_POWER_ON) {
			r = e->ops->hw_lock(e->ctx, in->id, core);
			if (r)
				e->lock_refused++;
			m->h.status = r ? r : VENC_IPI_MSG_STATUS_OK;
		} else if (m->h.msg_id == VCU_IPIMSG_ENC_POWER_OFF) {
			m->h.status = e->ops->hw_unlock(e->ctx, in->id, core);
		} else {
			struct venc_vcu_ipi_msg_waitisr *w = data;

			e->irq_waits++;
			r = e->ops->wait_irq ? e->ops->wait_irq(e->ctx, in->id, core, VENC_IRQ_TIMEOUT_MS, &irq) : -1;
			if (r)
				e->irq_timeouts++;
			w->irq_status = irq;
			w->timeout = r ? 1 : 0;
		}
		ret = 1;
		break;
	case VCU_IPIMSG_ENC_PUT_BUFFER:
		in->puts++;
		if (in->vsi)
			drain(e, in);
		ret = 1;
		break;
	case VCU_IPIMSG_ENC_GET_BS_BUFFER:
		if (in->vsi)
			give_bs(e, in, data);
		else
			m->h.status = VENC_IPI_MSG_STATUS_FAIL;
		ret = 1;
		break;
	case VCU_IPIMSG_ENC_CHECK_CODEC_ID:
		/* The daemon names the codec it was opened for; the AP
		 * refuses any other. */
		if (m->codec_id == (int32_t)in->codec) {
			m->h.status = 0;
		} else {
			m->h.status = -1;
			in->codec_refused++;
		}
		ret = 1;
		break;
	default:
		in->bad++;
		ret = VCU_E_INVAL;
		break;
	}
	if (!ret && m->h.msg_id != VCU_IPIMSG_ENC_DEINIT_DONE)
		in->failure = m->h.status;
	e->ops->lock(e->ctx);
	in->users--;
	e->ops->unlock(e->ctx);
	return ret;
}

void venc_core_init(struct venc_core *e, struct vcu_core *vcu, const struct venc_core_ops *ops, void *ctx)
{
	ZERO(e, sizeof(*e));
	e->vcu = vcu;
	e->ops = ops;
	e->ctx = ctx;
	vcu_core_register(vcu, IPI_VENC_COMMON, handler, e);
}

/* vcu_enc_send_msg: the send's own failure, else the daemon's answer. */
static int send(struct venc_inst *in, const void *msg, unsigned len, int64_t timeout_ms)
{
	int r;

	in->failure = 0;
	r = vcu_core_send(in->core->vcu, IPI_VENC_COMMON, msg, len, timeout_ms);
	if (r)
		return r;
	return in->failure ? VENC_E_ENCODE : 0;
}

static void drop(struct venc_inst *in)
{
	struct venc_core *e = in->core;
	unsigned k;

	e->ops->lock(e->ctx);
	for (k = 0; k < VENC_CORE_INSTS; k++)
		if (e->inst[k] == in)
			e->inst[k] = 0;
	while (in->users) {
		e->ops->unlock(e->ctx);
		e->ops->pause(e->ctx);
		e->ops->lock(e->ctx);
	}
	e->ops->unlock(e->ctx);
}

int venc_inst_open(struct venc_core *e, struct venc_inst *in, uint32_t codec, int64_t timeout_ms)
{
	struct venc_ap_ipi_msg_init msg;
	unsigned k, slot = VENC_CORE_INSTS;
	int r;

	if (codec != VENC_H264 && codec != VENC_H265)
		return VCU_E_INVAL;
	ZERO(in, sizeof(*in));
	in->core = e;
	in->codec = codec;
	e->ops->lock(e->ctx);
	for (k = 0; k < VENC_CORE_INSTS; k++)
		if (!e->inst[k] && slot == VENC_CORE_INSTS)
			slot = k;
	if (slot == VENC_CORE_INSTS) {
		e->ops->unlock(e->ctx);
		return VCU_E_PERM;
	}
	/* Ids are never 0 and never one in use. */
	do {
		e->next_id = e->next_id >= 0x7FFFFFFFu ? 1 : e->next_id + 1;
	} while (find(e, e->next_id));
	in->id = e->next_id;
	e->inst[slot] = in;
	e->ops->unlock(e->ctx);

	ZERO(&msg, sizeof(msg));
	msg.h.msg_id = AP_IPIMSG_ENC_INIT;
	msg.h.ctx_id = in->id;
	msg.h.ap_inst_addr = in->id;
	r = send(in, &msg, sizeof(msg), timeout_ms);
	if (!r && !in->vsi)
		r = VENC_E_ENCODE;
	if (r)
		drop(in);
	return r;
}

int venc_inst_close(struct venc_inst *in, int64_t timeout_ms)
{
	struct venc_ap_ipi_msg_deinit msg;
	int r;

	ZERO(&msg, sizeof(msg));
	msg.h.msg_id = AP_IPIMSG_ENC_DEINIT;
	msg.h.ctx_id = in->id;
	msg.h.vcu_inst_addr = in->vcu_inst;
	r = send(in, &msg, sizeof(msg), timeout_ms);
	drop(in);
	in->vsi = 0;
	return r;
}

static int set_param(struct venc_inst *in, uint32_t id, uint32_t items, uint32_t value, int64_t timeout_ms)
{
	struct venc_ap_ipi_msg_set_param msg;
	uint32_t k;
	int r;

	ZERO(&msg, sizeof(msg));
	msg.h.msg_id = AP_IPIMSG_ENC_SET_PARAM;
	msg.h.ctx_id = in->id;
	msg.h.vcu_inst_addr = in->vcu_inst;
	msg.param_id = id;
	msg.data_item = items;
	for (k = 0; k < items; k++)
		msg.data[k] = value;
	r = send(in, &msg, sizeof(msg), timeout_ms);
	/* venc_set_param: whether the daemon encodes before it answers is
	 * read again after each. */
	in->sync = in->vsi->sync_mode;
	return r;
}

int venc_inst_configure(struct venc_inst *in, const struct venc_param *p, int64_t timeout_ms)
{
	struct venc_vcu_config *c;
	unsigned k;
	int r;

	if (!in->vsi || !p->width || !p->height || p->buf_width < p->width || p->buf_height < p->height)
		return VCU_E_INVAL;
	c = &in->vsi->config;
	/* venc_set_param (VENC_SET_PARAM_ENC): the fields it writes, those
	 * the AP has no use for as the stock driver's defaults leave them. */
	c->ctx_id = in->id;
	c->priority = 0;
	c->sysram_enable = 0;
	c->slbc_cpu_used_performance = 0;
	c->input_fourcc = p->input_fourcc;
	c->bitrate = p->bitrate;
	c->pic_w = p->width;
	c->pic_h = p->height;
	c->buf_w = p->buf_width;
	c->buf_h = p->buf_height;
	c->gop_size = p->gop_size;
	c->framerate = p->framerate;
	c->intra_period = p->intra_period;
	c->operationrate = p->operationrate;
	c->bitratemode = p->bitratemode;
	c->roion = 0;
	c->scenario = p->scenario;
	c->prependheader = p->prependheader;
	c->heif_grid_size = 0;
	c->max_w = 0;
	c->max_h = 0;
	c->num_b_frame = p->num_b_frame;
	c->slbc_ready = 0;
	c->slbc_addr = 0;
	c->i_qp = p->i_qp;
	c->p_qp = p->p_qp;
	c->b_qp = p->b_qp;
	c->svp_mode = 0;
	c->tsvc = 0;
	c->highquality = 0;
	c->max_qp = c->max_qp_1 = c->max_qp_2 = p->max_qp;
	c->min_qp = c->min_qp_1 = c->min_qp_2 = p->min_qp;
	c->i_p_qp_delta = 0;
	c->qp_control_mode = 0;
	c->frame_level_qp = 0;
	c->dummynal = 0;
	if (p->color_desc)
		c->color_desc = *p->color_desc;
	c->profile = p->profile;
	c->level = p->level;
	c->wfd = 0;
	r = set_param(in, VENC_SET_PARAM_ENC, 0, 0, timeout_ms);
	if (r)
		return r;
	for (k = 0; k < VENC_MAX_PLANES; k++)
		in->sizeimage[k] = in->vsi->sizeimage[k];
	return 0;
}

int venc_inst_set_param(struct venc_inst *in, uint32_t id, uint32_t value, int64_t timeout_ms)
{
	uint32_t items;

	if (!in->vsi)
		return VCU_E_INVAL;
	/* vcu_enc_set_param's values for each. */
	switch (id) {
	case VENC_SET_PARAM_FORCE_INTRA:
	case VENC_SET_PARAM_SKIP_FRAME:
	case VENC_SET_PARAM_PREPEND_HEADER:
		items = 0;
		break;
	case VENC_SET_PARAM_ADJUST_BITRATE:
	case VENC_SET_PARAM_ADJUST_FRAMERATE:
	case VENC_SET_PARAM_GOP_SIZE:
	case VENC_SET_PARAM_INTRA_PERIOD:
	case VENC_SET_PARAM_SCENARIO:
	case VENC_SET_PARAM_NONREFP:
	case VENC_SET_PARAM_DETECTED_FRAMERATE:
	case VENC_SET_PARAM_RFS_ON:
	case VENC_SET_PARAM_PREPEND_SPSPPS_TO_IDR:
	case VENC_SET_PARAM_OPERATION_RATE:
	case VENC_SET_PARAM_BITRATE_MODE:
	case VENC_SET_PARAM_NONREFPFREQ:
	case VENC_SET_PARAM_ADJUST_I_P_QP_DELTA:
	case VENC_SET_PARAM_ADJUST_FRAME_LEVEL_QP:
		items = 1;
		break;
	case VENC_SET_PARAM_ADJUST_MAX_QP:
	case VENC_SET_PARAM_ADJUST_MIN_QP:
		items = 3;
		break;
	default:
		return VCU_E_INVAL;
	}
	return set_param(in, id, items, value, timeout_ms);
}

int venc_inst_encode(struct venc_inst *in, uint32_t mode, const struct venc_frame *fb, const struct venc_bs *bs,
		     int64_t timeout_ms)
{
	struct venc_core *e = in->core;
	struct venc_vsi *v = in->vsi;
	struct venc_ap_ipi_msg_enc msg;
	unsigned p;
	int r;

	if (!v || (mode != VENC_BS_MODE_SEQ_HDR && mode != VENC_BS_MODE_FRAME && mode != VENC_BS_MODE_FRAME_FINAL) ||
	    (mode == VENC_BS_MODE_SEQ_HDR && (fb || !bs)) || (mode == VENC_BS_MODE_FRAME && (!fb || !bs)) ||
	    (fb && (fb->index >= VENC_MAX_FB_NUM || fb->planes < 1 || fb->planes > 3)) ||
	    (bs && bs->index >= VENC_MAX_FB_NUM))
		return VCU_E_INVAL;
	e->ops->lock(e->ctx);
	if ((fb && (in->frames_out & BIT(fb->index))) || (bs && (in->bs_out & BIT(bs->index)))) {
		e->ops->unlock(e->ctx);
		return VCU_E_INVAL;
	}
	/* The encoder has them from now: an asynchronous one may give them
	 * back before it answers. */
	if (fb)
		in->frames_out |= BIT(fb->index);
	if (bs) {
		in->bs_out |= BIT(bs->index);
		in->bs_size[bs->index] = bs->size;
	}
	e->ops->unlock(e->ctx);

	ZERO(&msg, sizeof(msg));
	msg.h.msg_id = AP_IPIMSG_ENC_ENCODE;
	msg.h.ctx_id = in->id;
	msg.h.vcu_inst_addr = in->vcu_inst;
	msg.bs_mode = (uint8_t)mode;
	/* venc_encode_header, venc_encode_frame, venc_encode_frame_final. */
	v->venc.venc_bs_va = bs ? (uint64_t)bs->index + 1 : 0;
	v->venc.venc_fb_va = fb ? (uint64_t)fb->index + 1 : 0;
	if (fb && mode == VENC_BS_MODE_FRAME)
		v->venc.timestamp = fb->timestamp;
	/* vcu_enc_encode. */
	ZERO(v->venc.input_addr, sizeof(v->venc.input_addr));
	ZERO(v->venc.fb_dma, sizeof(v->venc.fb_dma));
	v->venc.bs_addr = 0;
	v->venc.bs_dma = 0;
	v->meta_addr = 0;
	v->meta_size = 0;
	v->meta_offset = 0;
	v->qpmap_addr = 0;
	v->qpmap_size = 0;
	v->is_aosp_qpmap = 0;
	v->adab_addr = 0;
	v->adab_size = 0;
	v->qprects_addr = 0;
	v->qprects_size = 0;
	v->qprects_meta_size = 0;
	v->dynamicparams_addr = 0;
	v->dynamicparams_size = 0;
	v->dynamicparams_offset = 0;
	v->general_buf_dma = 0;
	v->general_buf_fd = -1;
	v->general_buf_size = 0;
	if (fb) {
		msg.fb_num_planes = (uint8_t)fb->planes;
		for (p = 0; p < fb->planes; p++) {
			v->venc.input_addr[p] = fb->dma[p];
			v->venc.fb_dma[p] = fb->dma[p];
			msg.input_size[p] = fb->size[p];
			msg.data_offset[p] = fb->offset[p];
		}
	}
	if (bs) {
		v->venc.bs_addr = bs->dma;
		v->venc.bs_dma = bs->dma;
		msg.bs_size = bs->size;
	}
	v->config.sysram_enable = 0;
	in->state = in->bytes = in->key = 0;
	r = send(in, &msg, sizeof(msg), timeout_ms);
	if (r) {
		/* The stock driver gives both back as failed. */
		e->ops->lock(e->ctx);
		if (fb)
			in->frames_out &= ~BIT(fb->index);
		if (bs)
			in->bs_out &= ~BIT(bs->index);
		e->ops->unlock(e->ctx);
		return r;
	}
	/* mtk_venc_encode_header reads the header off the list whatever the
	 * mode; a synchronous encoder's frames are there too. */
	if (mode == VENC_BS_MODE_SEQ_HDR || in->sync)
		drain(e, in);
	return 0;
}

int venc_inst_give_bs(struct venc_inst *in, const struct venc_bs *bs)
{
	struct venc_core *e = in->core;
	unsigned k;
	int r = 0;

	if (bs->index >= VENC_MAX_FB_NUM)
		return VCU_E_INVAL;
	e->ops->lock(e->ctx);
	for (k = 0; k < in->spares; k++)
		if (in->spare[k].index == bs->index)
			r = VCU_E_INVAL;
	if (r || (in->bs_out & BIT(bs->index)) || in->spares >= sizeof(in->spare) / sizeof(in->spare[0]))
		r = VCU_E_INVAL;
	else
		in->spare[in->spares++] = *bs;
	e->ops->unlock(e->ctx);
	return r;
}

int venc_inst_take(struct venc_inst *in, struct venc_done *d)
{
	struct venc_core *e = in->core;
	int r = 0;

	e->ops->lock(e->ctx);
	if (in->done_n) {
		*d = in->done[in->done_rd];
		in->done_rd = (in->done_rd + 1) % VENC_DONE_MAX;
		in->done_n--;
		r = 1;
	}
	e->ops->unlock(e->ctx);
	return r;
}
