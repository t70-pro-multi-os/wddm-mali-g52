// SPDX-License-Identifier: GPL-2.0
/*
 * The made-up daemon's H.264, HEVC and VP9 decoder: the decoder side of a
 * decoder instance (AP_IPIMSG_DEC_*), as the stock daemon speaks it, with
 * the repository's parsers in place of the hardware. It
 * decodes headers only: what reaches the AP is a frame buffer that names
 * the picture and the bitstream it came from, and the DPB's frames on the
 * free list when the parser no longer needs them, so the AP side can check
 * what the stock decoder can only show on the tablet: the bitstream
 * arrives whole, every frame comes back, and the decoder holds the frames
 * DXVA refers to. An HEVC picture drops the frames its reference picture
 * set does not name when it starts, so those come back during the next
 * picture's START, as the spec's decoding process has it. A VP9 frame
 * keeps the frames its reference slots hold once it has refreshed them,
 * and a hidden frame (show_frame 0) is decoded but not displayed.
 *
 * The stock AP does not tell the daemon an instance's codec; the daemon
 * names the codec it decodes in its codec check, and the AP refuses one
 * other than the instance's. This one takes the codec from the first
 * bitstream: a VP9 frame marker, an HEVC NAL unit header, or else H.264.
 *
 * For each AP_IPIMSG_DEC_START the decoder does what the stock one asks of
 * the AP around a decode: the codec check (the first time), the core's
 * lock, its interrupt and its unlock, and PUT_FRAME_BUFFER; then the
 * answer. A START with no frame buffer reads the sequence header only and
 * answers VDEC_RES_CHANGE with the picture's size. Each frame is output at
 * once (the rebuilt sets ask for no reordering).
 *
 * The frame buffer gets, at the start of each of its two planes, a
 * struct fakedec_frame (fakedec.h).
 */
#include "bionic.h"
#include "vcu_uapi.h"
#include "fakedec.h"
#include "../../../tools/windows/vdectest/h264parse.h"
#include "../../../tools/windows/vdectest/hevcparse.h"
#include "../../../tools/windows/vdectest/vp9parse.h"

#define LOG(...) __android_log_print(4, "fakedec", __VA_ARGS__)
#define INSTS 2
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define SLOTS MAX2(MAX2(H264_MAX_SLOTS, HEVC_MAX_SLOTS), VP9_MAX_SLOTS)
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* The instances' VSIs, in the writable data the shared memory covers. */
struct vdec_vsi fake_vsi[INSTS] = { { .ctx_id = 1 }, { .ctx_id = 2 } };

struct inst {
	int used;
	struct vdec_vsi *vsi;
	uint32_t codec;			/* VDEC_H264, VDEC_H265 or VDEC_VP9, 0 before the first START */
	H264Parser *p;
	HevcParser *hp;
	Vp9Parser *vp;
	uint32_t fb_of_slot[SLOTS];	/* frame index + 1, 0 none */
	int checked;
	uint32_t decoded;
	/* The START in progress. */
	int fd;
	uint32_t cur_fb, hash;
	int failed;
};

static struct inst insts[INSTS];

static uint32_t fnv1a(const uint8_t *p, size_t n)
{
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static void *map_iova(int fd, uint64_t iova, size_t len, int prot)
{
	struct map_obj m;
	void *p;

	memset(&m, 0, sizeof(m));
	m.map_type = MAP_TYPE_SHMEM_MM;
	if (ioctl(fd, VCU_SET_MMAP_TYPE, &m) < 0)
		return 0;
	p = mmap(0, (len + 4095) & ~(size_t)4095, prot, MAP_SHARED, fd, (long)(MAP_SHMEM_MM_BASE + iova));
	return p == MAP_FAILED ? 0 : p;
}

/* A request to the AP on IPI_VDEC_COMMON; the AP answers in h.status. */
static int ask(struct inst *in, uint32_t msg_id, int32_t status, int32_t id, uint64_t payload)
{
	struct share_obj o;
	struct vdec_vcu_ipi_ack m;

	memset(&m, 0, sizeof(m));
	m.h.msg_id = msg_id;
	m.h.ctx_id = in->vsi->ctx_id;
	m.h.ap_inst_addr = in->vsi->ctx_id;
	m.h.status = status;
	m.id = id;
	m.payload = payload;
	memset(&o, 0, sizeof(o));
	o.id = IPI_VDEC_COMMON;
	o.len = sizeof(m);
	memcpy(o.share_buf, &m, sizeof(m));
	if (ioctl(in->fd, VCU_SET_OBJECT, &o) < 0)
		return -1;
	memcpy(&m, o.share_buf, sizeof(m));
	return m.h.status;
}

static void push(struct ring_fb_list *l, uint32_t fb)
{
	struct vdec_fb_entry *e = &l->fb_list[l->write_idx];

	memset(e, 0, sizeof(*e));
	e->vdec_fb_va = fb;
	l->write_idx = l->write_idx == DEC_MAX_FB_NUM - 1 ? 0 : l->write_idx + 1;
	l->count++;
}

/* The parser's picture: the frame buffer of this START gets it. A frame
 * still on the parser's slot is one the parser no longer holds (it took
 * the slot as free): it goes on the free list. */
static int frame_out(struct inst *in, unsigned slot, int poc, unsigned width, unsigned height, unsigned slices,
		     unsigned frame_num)
{
	struct vdec_vsi *v = in->vsi;
	struct fakedec_frame f;
	uint8_t *y, *c;

	if (slot >= SLOTS || !in->cur_fb) {
		in->failed = 1;
		return -1;
	}
	if (in->fb_of_slot[slot] && in->fb_of_slot[slot] != in->cur_fb)
		push(&in->vsi->list_free, in->fb_of_slot[slot]);
	in->fb_of_slot[slot] = in->cur_fb;
	y = map_iova(in->fd, v->dec.fb_dma[0], v->pic.fb_sz[0], PROT_READ | PROT_WRITE);
	c = map_iova(in->fd, v->dec.fb_dma[1], v->pic.fb_sz[1], PROT_READ | PROT_WRITE);
	if (!y || !c) {
		LOG("cannot map the frame buffer at 0x%llx and 0x%llx", (unsigned long long)v->dec.fb_dma[0],
		    (unsigned long long)v->dec.fb_dma[1]);
		in->failed = 1;
		return -1;
	}
	memset(&f, 0, sizeof(f));
	f.magic = FAKEDEC_MAGIC;
	f.decode_index = in->decoded++;
	f.hash = in->hash;
	f.poc = poc;
	f.width = width;
	f.height = height;
	f.slices = slices;
	f.frame_num = frame_num;
	memcpy(y, &f, sizeof(f));
	memcpy(c, &f, sizeof(f));
	munmap(y, v->pic.fb_sz[0]);
	munmap(c, v->pic.fb_sz[1]);
	return 0;
}

static int on_picture(void *ctx, const H264Picture *pic)
{
	return frame_out(ctx, pic->pp.CurrPic.bPicEntry & 0x7F, pic->poc, pic->width, pic->height, pic->num_slices,
			 pic->pp.frame_num);
}

static int on_hevc_picture(void *ctx, const HevcPicture *pic)
{
	return frame_out(ctx, pic->pp.CurrPic.bPicEntry & 0x7F, pic->poc, pic->width, pic->height, pic->num_slices,
			 0);
}

/* A VP9 frame: its decode index in place of a picture order count. */
static int on_vp9_picture(void *ctx, const Vp9Picture *pic)
{
	return frame_out(ctx, pic->pp.CurrPic.bPicEntry & 0x7F, (int)pic->decode_index, pic->width, pic->height, 1,
			 0);
}

static void on_output(void *ctx, int slot, unsigned decode_index, int poc)
{
	struct inst *in = ctx;

	(void)decode_index, (void)poc;
	if (slot >= 0 && slot < SLOTS && in->fb_of_slot[slot])
		push(&in->vsi->list_disp, in->fb_of_slot[slot]);
}

static void on_vp9_output(void *ctx, int slot, unsigned width, unsigned height, unsigned decode_index, int existing)
{
	(void)width, (void)height, (void)existing;
	on_output(ctx, slot, decode_index, 0);
}

static int slot_busy(const struct inst *in, unsigned s)
{
	if (in->vp)
		return s < VP9_MAX_SLOTS && in->vp->surface_busy[s];
	if (in->hp)
		return s < HEVC_MAX_SLOTS && in->hp->slot_busy[s];
	return in->p && s < H264_MAX_SLOTS && in->p->slot_busy[s];
}

/* Frames the parser no longer holds go back on the free list. */
static void release(struct inst *in, int all)
{
	unsigned s;

	for (s = 0; s < SLOTS; s++) {
		if (!in->fb_of_slot[s] || (slot_busy(in, s) && !all))
			continue;
		push(&in->vsi->list_free, in->fb_of_slot[s]);
		in->fb_of_slot[s] = 0;
	}
}

/* The sequence as the first picture gives it. */
struct header {
	int found;
	unsigned width, height, crop[4], refs, depth;	/* crop: left, right, top, bottom */
};

static int on_header(void *ctx, const H264Picture *pic)
{
	struct header *h = ctx;

	h->found = 1;
	h->width = pic->width;
	h->height = pic->height;
	h->crop[0] = pic->crop_left;
	h->crop[1] = pic->crop_right;
	h->crop[2] = pic->crop_top;
	h->crop[3] = pic->crop_bottom;
	h->refs = pic->pp.num_ref_frames;
	h->depth = 8;
	return 0;
}

static int on_hevc_header(void *ctx, const HevcPicture *pic)
{
	struct header *h = ctx;

	h->found = 1;
	h->width = pic->width;
	h->height = pic->height;
	h->crop[0] = pic->crop_left;
	h->crop[1] = pic->crop_right;
	h->crop[2] = pic->crop_top;
	h->crop[3] = pic->crop_bottom;
	h->refs = pic->pp.sps_max_dec_pic_buffering_minus1;
	h->depth = 8 + ((pic->pp.wFormatAndSequenceInfoFlags >> 3) & 7);
	return 0;
}

static int on_vp9_header(void *ctx, const Vp9Picture *pic)
{
	struct header *h = ctx;

	h->found = 1;
	h->width = pic->width;
	h->height = pic->height;
	h->refs = 8;			/* the reference slots */
	h->depth = pic->bit_depth;
	return 0;
}

/* A START with no frame buffer: the sequence's size from the first picture. */
static int read_header(struct inst *in, const uint8_t *bs, size_t len)
{
	struct vdec_vsi *v = in->vsi;
	struct header h;
	uint32_t w, hh;

	memset(&h, 0, sizeof(h));
	if (in->codec == VDEC_VP9) {
		Vp9Parser *t = calloc(1, sizeof(*t));

		if (!t)
			return -1;
		vp9_init(t, NULL, NULL);
		vp9_feed(t, bs, len, on_vp9_header, &h);
		free(t);
	} else if (in->codec == VDEC_H265) {
		HevcParser *t = calloc(1, sizeof(*t));

		if (!t)
			return -1;
		hevc_init(t, 0, 0);
		t->max_bit_depth_minus8 = 2;
		hevc_run(t, bs, len, 1, on_hevc_header, &h);
		hevc_free(t);
		free(t);
	} else {
		H264Parser *t = calloc(1, sizeof(*t));

		if (!t)
			return -1;
		h264_init(t, 0, 0);
		h264_run(t, bs, len, 1, on_header, &h);
		h264_free(t);
		free(t);
	}
	if (!h.found) {
		v->dec.vdec_changed_info = VDEC_NEED_SEQ_HEADER;
		return 0;
	}
	w = h.width;
	hh = h.height;
	v->pic.pic_w = w;
	v->pic.pic_h = hh;
	v->pic.buf_w = (w + 63) & ~63u;
	v->pic.buf_h = (hh + 63) & ~63u;
	v->pic.fb_sz[0] = v->pic.buf_w * v->pic.buf_h * (h.depth > 8 ? 2 : 1);
	v->pic.fb_sz[1] = v->pic.fb_sz[0] / 2;
	v->pic.bitdepth = h.depth;
	v->pic.fourcc = h.depth > 8 ? FOURCC('P', '0', '1', '0') : FOURCC('N', 'V', '1', '2');
	v->crop.left = (int32_t)h.crop[0];
	v->crop.top = (int32_t)h.crop[2];
	v->crop.width = w - h.crop[0] - h.crop[1];
	v->crop.height = hh - h.crop[2] - h.crop[3];
	v->dec.dpb_sz = h.refs + 1u;
	v->dec.vdec_changed_info = VDEC_RES_CHANGE;
	LOG("header: %ux%u, %u bits, crop %ux%u, %u reference frames", w, hh, h.depth, v->crop.width,
	    v->crop.height, h.refs);
	return 0;
}

/* The instance's codec, from its first bitstream, and its parser. */
static int take_codec(struct inst *in, const uint8_t *bs, size_t len)
{
	if (len && (bs[0] & 0xC0) == 0x80)
		in->codec = VDEC_VP9;	/* frame_marker; H.264 and HEVC start with a start code */
	else
		in->codec = hevc_probe(bs, len) ? VDEC_H265 : VDEC_H264;
	if (in->codec == VDEC_VP9) {
		in->vp = calloc(1, sizeof(*in->vp));
		if (!in->vp)
			return -1;
		vp9_init(in->vp, on_vp9_output, in);
	} else if (in->codec == VDEC_H265) {
		in->hp = calloc(1, sizeof(*in->hp));
		if (!in->hp)
			return -1;
		hevc_init(in->hp, on_output, in);
		in->hp->max_bit_depth_minus8 = 2;
	} else {
		in->p = calloc(1, sizeof(*in->p));
		if (!in->p)
			return -1;
		h264_init(in->p, on_output, in);
	}
	return 0;
}

static int start(struct inst *in, const struct vdec_ap_ipi_dec_start *m)
{
	struct vdec_vsi *v = in->vsi;
	size_t len = m->data[0];
	uint8_t *bs;
	int r = 0;

	if (!len || len > m->data[1] || !v->dec.vdec_bs_va || v->dec.vdec_bs_va > DEC_MAX_BS_NUM)
		return -1;
	bs = map_iova(in->fd, v->dec.bs_dma, len, PROT_READ);
	if (!bs) {
		LOG("cannot map the bitstream at 0x%llx", (unsigned long long)v->dec.bs_dma);
		return -1;
	}
	if (!in->codec && take_codec(in, bs, len)) {
		munmap(bs, len);
		return -1;
	}
	if (!in->checked) {
		if (ask(in, VCU_IPIMSG_DEC_CHECK_CODEC_ID, 0, (int32_t)in->codec, 0)) {
			LOG("the AP says the codec is not %s",
			    in->codec == VDEC_VP9 ? "VP9" : in->codec == VDEC_H265 ? "HEVC" : "H.264");
			munmap(bs, len);
			return -1;
		}
		in->checked = 1;
	}
	in->hash = fnv1a(bs, len);
	v->dec.vdec_changed_info = 0;
	if (!v->dec.vdec_fb_va) {
		r = read_header(in, bs, len);
		munmap(bs, len);
		return r;
	}
	if (v->dec.vdec_fb_va > DEC_MAX_FB_NUM || !v->pic.fb_sz[0]) {
		munmap(bs, len);
		return -1;
	}
	in->cur_fb = (uint32_t)v->dec.vdec_fb_va;
	in->failed = 0;
	if (ask(in, VCU_IPIMSG_DEC_LOCK_CORE, 0, 0, 0)) {
		munmap(bs, len);
		return -1;
	}
	if (ask(in, VCU_IPIMSG_DEC_WAITISR, MTK_VDEC_CORE, 0, 0))
		r = -1;
	ask(in, VCU_IPIMSG_DEC_UNLOCK_CORE, 0, 0, 0);
	if (!r && (in->vp   ? vp9_feed(in->vp, bs, len, on_vp9_picture, in)
		   : in->hp ? hevc_feed(in->hp, bs, len, on_hevc_picture, in)
			    : h264_feed(in->p, bs, len, on_picture, in))) {
		LOG("parse: %s", in->vp ? in->vp->err : in->hp ? in->hp->err : in->p->err);
		r = -1;
	}
	munmap(bs, len);
	if (!r && in->failed)
		r = -1;
	/* No reordering: every frame waiting goes out now (a VP9 frame
	 * already has). */
	if (in->hp)
		hevc_flush(in->hp);
	else if (in->p)
		h264_flush(in->p);
	release(in, 0);
	in->cur_fb = 0;
	if (v->list_free_bs.count == DEC_MAX_BS_NUM)
		return -1;
	v->list_free_bs.vdec_bs_va_list[v->list_free_bs.write_idx] = v->dec.vdec_bs_va;
	v->list_free_bs.write_idx = (v->list_free_bs.write_idx + 1) % DEC_MAX_BS_NUM;
	++v->list_free_bs.count;
	ask(in, VCU_IPIMSG_DEC_PUT_FRAME_BUFFER, 0, 0, 0);
	return r;
}

/* VDEC_FLUSH and the drains: the DPB goes, every frame comes back. */
static void reset(struct inst *in, uint32_t drain)
{
	unsigned i;

	if (in->vp) {
		for (i = 0; i < 8; i++)
			in->vp->ref[i].surface = -1;
		memset(in->vp->surface_busy, 0, sizeof(in->vp->surface_busy));
	} else if (in->hp) {
		if (drain != VDEC_FLUSH)
			hevc_flush(in->hp);
		memset(in->hp->dpb, 0, sizeof(in->hp->dpb));
		memset(in->hp->slot_busy, 0, sizeof(in->hp->slot_busy));
	} else if (in->p) {
		if (drain != VDEC_FLUSH)
			h264_flush(in->p);
		for (i = 0; i < 17; i++)
			memset(&in->p->dpb[i], 0, sizeof(in->p->dpb[i]));
		memset(in->p->slot_busy, 0, sizeof(in->p->slot_busy));
	}
	release(in, 1);
}

static struct inst *by_vsi(uint64_t addr)
{
	unsigned k;

	for (k = 0; k < INSTS; k++)
		if (insts[k].used && (uint64_t)(uintptr_t)insts[k].vsi == addr)
			return &insts[k];
	return 0;
}

int fakedec_message(int fd, const struct share_obj *msg, struct share_obj *out)
{
	const struct vdec_ap_ipi_cmd *c = (const void *)msg->share_buf;
	struct vdec_vcu_ipi_ack a;
	struct inst *in = 0;
	unsigned k;
	int32_t status = 0;

	memset(&a, 0, sizeof(a));
	a.h.ctx_id = c->ctx_id;
	switch (c->msg_id) {
	case AP_IPIMSG_DEC_INIT: {
		const struct vdec_ap_ipi_init *m = (const void *)msg->share_buf;
		struct vdec_vcu_ipi_init_ack *ia = (void *)&a;

		a.h.msg_id = VCU_IPIMSG_DEC_INIT_DONE;
		a.h.ap_inst_addr = m->h.ap_inst_addr;
		for (k = 0; k < INSTS && insts[k].used; k++)
			;
		if (k == INSTS) {
			status = -2;	/* VDEC_IPI_MSG_STATUS_MAX_INST */
			break;
		}
		in = &insts[k];
		memset(in, 0, sizeof(*in));
		in->vsi = &fake_vsi[k];
		memset(in->vsi, 0, sizeof(*in->vsi));
		in->vsi->ctx_id = (uint32_t)m->h.ap_inst_addr;
		in->vsi->input_driven = NON_INPUT_DRIVEN;
		in->used = 1;
		ia->vcu_inst_addr = (uint64_t)(uintptr_t)in->vsi;
		LOG("instance %u for the AP's %u", k, in->vsi->ctx_id);
		break;
	}
	case AP_IPIMSG_DEC_START:
	case AP_IPIMSG_DEC_DEINIT:
	case AP_IPIMSG_DEC_RESET:
	case AP_IPIMSG_DEC_SET_PARAM:
		in = by_vsi(c->vcu_inst_addr);
		a.h.msg_id = c->msg_id == AP_IPIMSG_DEC_START	 ? VCU_IPIMSG_DEC_START_DONE
			     : c->msg_id == AP_IPIMSG_DEC_DEINIT ? VCU_IPIMSG_DEC_DEINIT_DONE
			     : c->msg_id == AP_IPIMSG_DEC_RESET	 ? VCU_IPIMSG_DEC_RESET_DONE
								 : VCU_IPIMSG_DEC_SET_PARAM_DONE;
		if (!in) {
			status = -4;	/* VDEC_IPI_MSG_STATUS_INVALID_ID */
			break;
		}
		a.h.ap_inst_addr = in->vsi->ctx_id;
		in->fd = fd;
		if (c->msg_id == AP_IPIMSG_DEC_START) {
			status = start(in, (const void *)msg->share_buf);
		} else if (c->msg_id == AP_IPIMSG_DEC_RESET) {
			reset(in, c->drain_type);
		} else if (c->msg_id == AP_IPIMSG_DEC_DEINIT) {
			if (in->hp)
				hevc_free(in->hp);
			if (in->p)
				h264_free(in->p);
			free(in->vp);
			free(in->hp);
			free(in->p);
			in->used = 0;
			LOG("instance for the AP's %u closed, %u pictures", in->vsi->ctx_id, in->decoded);
		}
		break;
	default:
		return 0;
	}
	a.h.status = status;
	memset(out, 0, sizeof(*out));
	out->id = msg->id;
	out->len = sizeof(a);
	memcpy(out->share_buf, &a, sizeof(a));
	return 1;
}
