// SPDX-License-Identifier: GPL-2.0
/*
 * The made-up daemon's encoder: the encoder side of an encoder instance
 * (AP_IPIMSG_ENC_*), as the stock daemon speaks it, writing real streams
 * a player decodes. Key frames carry every macroblock as PCM samples of
 * the input, the other frames skip every macroblock, so a decoder shows
 * each frame as the last key frame's input: the AP side can check what
 * the stock encoder can only show on the tablet. The input planes reach
 * the encoder as the AP named them, the bitstream comes back in the buffer
 * it came with, key frames fall where the configuration and the forced
 * key frames put them, and the configuration reaches the encoder (each
 * frame carries it, and the hash of the picture read, in a user data SEI
 * message, fakeenc.h).
 *
 * The stock AP does not tell the daemon the codec: the daemon asks with
 * its codec check, codec by codec, when it is configured. This one asks
 * for H.264 (VENC_H264) only; vendor.fakeenc.async set to 1 makes it
 * encode each frame during the next encode or the end of the stream and
 * give it back with VCU_IPIMSG_ENC_PUT_BUFFER, as an asynchronous encoder
 * does, putting a key frame's picture into another bitstream buffer it
 * asks for with VCU_IPIMSG_ENC_GET_BS_BUFFER (the frame then comes back in
 * two pieces), as an encoder that writes slices as they are done does;
 * vendor.fakeenc.bad set to 1 makes it put two entries on the free list
 * that name no buffer of the AP's.
 *
 * Around each frame it asks the AP to power core 0, waits for its
 * interrupt and lets it go, as the stock daemon does.
 */
#include "bionic.h"
#include "vcu_uapi.h"
#include "fakeenc.h"

#define LOG(...) __android_log_print(4, "fakeenc", __VA_ARGS__)
#define INSTS 2
#define QUEUE 8
#define PROT_RW (PROT_READ | PROT_WRITE)


/* The instances' VSIs, in the writable data the shared memory covers
 * (initialised, so not in .bss). */
struct venc_vsi fake_venc_vsi[INSTS] = { { .sync_mode = 1 }, { .sync_mode = 1 } };

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* The encoder's QUERY_CAP answers, where the stock library keeps its
 * own: H.264 Baseline, Main and High (a mask of the V4L2 menu's
 * profiles) up to level 4.1 (the menu's index) from NV12 in one or two
 * planes. */
struct mtk_video_fmt fake_venc_formats[MTK_MAX_ENC_CODECS_SUPPORT] = {
	{ FOURCC('N', 'M', '1', '2'), 2, 2, 0 },
	{ FOURCC('N', 'V', '1', '2'), 2, 1, 0 },
	{ FOURCC('H', '2', '6', '4'), 1, 1, 0 },
};

struct mtk_codec_framesizes fake_venc_sizes[MTK_MAX_ENC_CODECS_SUPPORT] = {
	{ FOURCC('H', '2', '6', '4'), 0x15, 12, 0, { 2, 1920, 2, 2, 1088, 2 } },
};

/* A frame as it came, with the configuration in force when it did: an
 * asynchronous encoder encodes it later as it was asked to then. */
struct qframe {
	uint64_t va, dma[3], timestamp;
	uint32_t size[3], offset[3], planes;
	struct venc_vcu_config cfg;
	int force;
	uint32_t forced, changes;
};

struct qbs {
	uint64_t va, dma;
	uint32_t size;
};

struct inst {
	int used, configured;
	struct venc_vsi *vsi;
	uint32_t codec;
	int fd;
	/* The stream so far. */
	uint32_t frames, since_key, frame_num, idr_id, forced, changes;
	int force;
	/* An asynchronous encoder's frames and bitstream buffers waiting. */
	struct qframe f[QUEUE];
	struct qbs b[QUEUE];
	unsigned nf, nb;
};

static struct inst insts[INSTS];
static int async_mode, bad_entries;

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

static void unmap(void *p, size_t len)
{
	if (p)
		munmap(p, (len + 4095) & ~(size_t)4095);
}

/* A request to the AP on IPI_VENC_COMMON; the message comes back with
 * the AP's answer in it. */
static int ask(struct inst *in, void *m, unsigned len)
{
	struct share_obj o;

	memset(&o, 0, sizeof(o));
	o.id = IPI_VENC_COMMON;
	o.len = len;
	memcpy(o.share_buf, m, len);
	if (ioctl(in->fd, VCU_SET_OBJECT, &o) < 0)
		return -1;
	memcpy(m, o.share_buf, len);
	return ((struct venc_msg_head *)m)->status;
}

static int ask_simple(struct inst *in, uint32_t msg_id, int32_t status, int32_t codec)
{
	struct venc_vcu_ipi_msg_common m;

	memset(&m, 0, sizeof(m));
	m.h.msg_id = msg_id;
	m.h.ctx_id = in->vsi->config.ctx_id;
	m.h.ap_inst_addr = in->vsi->config.ctx_id;
	m.h.status = status;
	m.codec_id = codec;
	return ask(in, &m, sizeof(m));
}

static uint32_t fnv(uint32_t h, const uint8_t *p, size_t n)
{
	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

/* Bits, most significant first. */
struct bw {
	uint8_t *d;
	size_t cap, n;
	uint32_t acc;
	unsigned bits;
	int over;
};

static void put(struct bw *w, uint32_t v, unsigned n)
{
	while (n--) {
		w->acc = w->acc << 1 | ((v >> n) & 1);
		if (++w->bits == 8) {
			if (w->n < w->cap)
				w->d[w->n++] = (uint8_t)w->acc;
			else
				w->over = 1;
			w->acc = 0;
			w->bits = 0;
		}
	}
}

/* Exp-Golomb, for values below 2^31. */
static void ue(struct bw *w, uint32_t v)
{
	uint32_t x = v + 1;
	unsigned len = 0;

	while ((x >> len) > 1)
		len++;
	put(w, 0, len);
	put(w, x, len + 1);
}

static void se(struct bw *w, int32_t v)
{
	ue(w, v > 0 ? (uint32_t)v * 2 - 1 : (uint32_t)-v * 2);
}

static void align0(struct bw *w)
{
	while (w->bits)
		put(w, 0, 1);
}

static void trailing(struct bw *w)
{
	put(w, 1, 1);
	align0(w);
}

/* A NAL unit: a start code, the header bytes, then the RBSP with
 * emulation prevention bytes. 0, or -1 when it does not fit. */
static int nal(uint8_t *out, size_t cap, size_t *pos, const uint8_t *hdr, unsigned hn, const uint8_t *rbsp,
	       size_t n)
{
	size_t p = *pos, i;
	unsigned zeros = 0;

	if (cap - p < 4 + hn)
		return -1;
	out[p++] = 0;
	out[p++] = 0;
	out[p++] = 0;
	out[p++] = 1;
	for (i = 0; i < hn; i++)
		out[p++] = hdr[i];
	for (i = 0; i < n; i++) {
		if (zeros >= 2 && rbsp[i] <= 3) {
			if (p >= cap)
				return -1;
			out[p++] = 3;
			zeros = 0;
		}
		if (p >= cap)
			return -1;
		out[p++] = rbsp[i];
		zeros = rbsp[i] ? 0 : zeros + 1;
	}
	*pos = p;
	return 0;
}

/* config.profile and level as the stock kernel gives them for H.264
 * (the V4L2 menus): profile_idc and its constraint flags, level_idc. */
static int h264_profile(uint32_t p, unsigned *idc, unsigned *flags)
{
	static const unsigned idcs[] = { 66, 66, 77, 88, 100 };

	if (p >= sizeof(idcs) / sizeof(idcs[0]))
		return -1;
	*idc = idcs[p];
	*flags = p == 1 ? 0x40 : 0;	/* constrained baseline: constraint_set1 */
	return 0;
}

static int h264_level(uint32_t l, unsigned *idc)
{
	static const unsigned idcs[] = { 10, 9, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62 };

	if (l >= sizeof(idcs) / sizeof(idcs[0]))
		return -1;
	*idc = idcs[l];
	return 0;
}

static unsigned mbs_w(const struct venc_vcu_config *c)
{
	return (c->pic_w + 15) / 16;
}

static unsigned mbs_h(const struct venc_vcu_config *c)
{
	return (c->pic_h + 15) / 16;
}

static void h264_sps(struct bw *w, const struct venc_vcu_config *c)
{
	unsigned idc, flags, level, cw = mbs_w(c) * 16 - c->pic_w, ch = mbs_h(c) * 16 - c->pic_h;
	const struct v4l2_mtk_color_desc *cd = &c->color_desc;
	int color = cd->color_primaries || cd->transform_character || cd->matrix_coeffs || cd->full_range;

	h264_profile(c->profile, &idc, &flags);
	h264_level(c->level, &level);
	put(w, idc, 8);
	put(w, flags, 8);
	put(w, level, 8);
	ue(w, 0);
	if (idc == 100) {
		ue(w, 1);	/* 4:2:0 */
		ue(w, 0);
		ue(w, 0);
		put(w, 0, 1);
		put(w, 0, 1);
	}
	ue(w, 4);		/* frame_num: 8 bits */
	ue(w, 2);		/* picture order from frame_num */
	ue(w, 1);
	put(w, 0, 1);
	ue(w, mbs_w(c) - 1);
	ue(w, mbs_h(c) - 1);
	put(w, 1, 1);		/* frame_mbs_only */
	put(w, 1, 1);
	put(w, cw || ch, 1);
	if (cw || ch) {
		ue(w, 0);
		ue(w, cw / 2);
		ue(w, 0);
		ue(w, ch / 2);
	}
	put(w, 1, 1);		/* VUI */
	put(w, 0, 1);
	put(w, 0, 1);
	put(w, color, 1);
	if (color) {
		put(w, 5, 3);
		put(w, cd->full_range != 0, 1);
		put(w, 1, 1);
		put(w, cd->color_primaries, 8);
		put(w, cd->transform_character, 8);
		put(w, cd->matrix_coeffs, 8);
	}
	put(w, 0, 1);
	put(w, c->framerate != 0, 1);
	if (c->framerate) {
		put(w, 1, 32);
		put(w, c->framerate * 2, 32);
		put(w, 1, 1);
	}
	put(w, 0, 1);
	put(w, 0, 1);
	put(w, 0, 1);
	put(w, 0, 1);
	trailing(w);
}

static void h264_pps(struct bw *w)
{
	ue(w, 0);
	ue(w, 0);
	put(w, 0, 1);		/* CAVLC */
	put(w, 0, 1);
	ue(w, 0);
	ue(w, 0);
	ue(w, 0);
	put(w, 0, 1);
	put(w, 0, 2);
	se(w, 0);
	se(w, 0);
	se(w, 0);
	put(w, 1, 1);		/* deblocking control: off in every slice */
	put(w, 0, 1);
	put(w, 0, 1);
	trailing(w);
}

static void sei_info(struct bw *w, const struct fakeenc_info *info)
{
	static const uint8_t uuid[16] = FAKEENC_UUID;
	const uint32_t *v = (const uint32_t *)info;
	unsigned k, size = 16 + (unsigned)sizeof(*info);

	put(w, 5, 8);		/* user_data_unregistered */
	for (k = size; k >= 255; k -= 255)
		put(w, 255, 8);
	put(w, k, 8);
	for (k = 0; k < 16; k++)
		put(w, uuid[k], 8);
	for (k = 0; k < FAKEENC_INFO_WORDS; k++) {
		put(w, v[k] & 0xFF, 8);
		put(w, (v[k] >> 8) & 0xFF, 8);
		put(w, (v[k] >> 16) & 0xFF, 8);
		put(w, v[k] >> 24, 8);
	}
	trailing(w);
}

/* The input as the AP named it: luma and interleaved chroma, each row of
 * buf_w bytes; with one plane the chroma follows buf_h luma rows. */
struct picture {
	const uint8_t *y, *uv;
	uint32_t stride, w, h;
};

static uint8_t luma(const struct picture *p, unsigned x, unsigned y)
{
	x = x < p->w ? x : p->w - 1;
	y = y < p->h ? y : p->h - 1;
	return p->y[(size_t)y * p->stride + x];
}

static uint8_t chroma(const struct picture *p, unsigned x, unsigned y, unsigned c)
{
	unsigned cw = p->w / 2, chh = p->h / 2;

	x = x < cw ? x : cw - 1;
	y = y < chh ? y : chh - 1;
	return p->uv[(size_t)y * p->stride + 2 * x + c];
}

static void h264_idr(struct bw *w, const struct venc_vcu_config *c, const struct picture *p, uint32_t idr_id)
{
	unsigned mx, my, x, y, k;

	ue(w, 0);
	ue(w, 7);		/* I, every slice */
	ue(w, 0);
	put(w, 0, 8);		/* frame_num */
	ue(w, idr_id);
	put(w, 0, 1);
	put(w, 0, 1);
	se(w, 0);
	ue(w, 1);		/* no deblocking */
	for (my = 0; my < mbs_h(c); my++)
		for (mx = 0; mx < mbs_w(c); mx++) {
			ue(w, 25);	/* I_PCM */
			align0(w);
			for (y = 0; y < 16; y++)
				for (x = 0; x < 16; x++)
					put(w, luma(p, mx * 16 + x, my * 16 + y), 8);
			for (k = 0; k < 2; k++)
				for (y = 0; y < 8; y++)
					for (x = 0; x < 8; x++)
						put(w, chroma(p, mx * 8 + x, my * 8 + y, k), 8);
		}
	trailing(w);
}

static void h264_skip(struct bw *w, const struct venc_vcu_config *c, uint32_t frame_num)
{
	ue(w, 0);
	ue(w, 5);		/* P, every slice */
	ue(w, 0);
	put(w, frame_num & 0xFF, 8);
	put(w, 0, 1);
	put(w, 0, 1);
	put(w, 0, 1);
	se(w, 0);
	ue(w, 1);
	ue(w, mbs_w(c) * mbs_h(c));	/* every macroblock skipped */
	trailing(w);
}

/* The parameter sets into out at *pos. */
static int headers(const struct venc_vcu_config *c, uint8_t *rbsp, size_t cap, uint8_t *out, size_t ocap,
		   size_t *pos)
{
	static const uint8_t sps_hdr = 0x67, pps_hdr = 0x68;
	struct bw w;

	memset(&w, 0, sizeof(w));
	w.d = rbsp;
	w.cap = cap;
	h264_sps(&w, c);
	if (w.over || nal(out, ocap, pos, &sps_hdr, 1, rbsp, w.n))
		return -1;
	memset(&w, 0, sizeof(w));
	w.d = rbsp;
	w.cap = cap;
	h264_pps(&w);
	return w.over || nal(out, ocap, pos, &pps_hdr, 1, rbsp, w.n) ? -1 : 0;
}

static int frame_key(const struct inst *in, const struct qframe *f)
{
	return in->frames == 0 || f->force || (f->cfg.intra_period && in->since_key >= f->cfg.intra_period);
}

/* One frame into a bitstream buffer, or with second the picture's NAL
 * unit into that one: the bytes in b (and *n2 those in second), or -1. */
static long encode_frame(struct inst *in, const struct qframe *f, const struct qbs *b, const struct qbs *second,
			 int *key, long *n2)
{
	const struct venc_vcu_config *c = &f->cfg;
	static const uint8_t sei_hdr = 0x06, idr_hdr = 0x65, p_hdr = 0x41;
	struct fakeenc_info info;
	struct picture pic;
	uint8_t *plane[3] = { 0, 0, 0 }, *out = 0, *out2 = 0, *rbsp = 0, *pic_out;
	size_t pos = 0, pos2 = 0, *pic_pos, pic_cap, cap = (size_t)mbs_w(c) * mbs_h(c) * 400 + 4096;
	unsigned k, y;
	long r = -1;
	struct bw w;

	for (k = 0; k < f->planes; k++) {
		plane[k] = map_iova(in->fd, f->dma[k], f->size[k], PROT_READ);
		if (!plane[k] || f->offset[k] >= f->size[k])
			goto out;
	}
	out = map_iova(in->fd, b->dma, b->size, PROT_RW);
	out2 = second ? map_iova(in->fd, second->dma, second->size, PROT_RW) : 0;
	rbsp = malloc(cap);
	if (!out || !rbsp || (second && !out2))
		goto out;
	pic.stride = c->buf_w;
	pic.w = c->pic_w;
	pic.h = c->pic_h;
	pic.y = plane[0] + f->offset[0];
	pic.uv = f->planes > 1 ? plane[1] + f->offset[1] : pic.y + (size_t)c->buf_w * c->buf_h;
	if ((size_t)c->buf_w * (c->pic_h - 1) + c->pic_w > f->size[0] - f->offset[0] ||
	    (f->planes > 1 ? (size_t)c->buf_w * (c->pic_h / 2 - 1) + c->pic_w > f->size[1] - f->offset[1]
			   : (size_t)c->buf_w * (c->buf_h + c->pic_h / 2 - 1) + c->pic_w > f->size[0] - f->offset[0])) {
		LOG("the input planes are too small");
		goto out;
	}

	*key = frame_key(in, f);
	memset(&info, 0, sizeof(info));
	info.magic = FAKEENC_MAGIC;
	info.frame = in->frames;
	info.hash = 2166136261u;
	for (y = 0; y < c->pic_h; y++)
		info.hash = fnv(info.hash, pic.y + (size_t)y * pic.stride, c->pic_w);
	for (y = 0; y < c->pic_h / 2; y++)
		info.hash = fnv(info.hash, pic.uv + (size_t)y * pic.stride, c->pic_w);
	info.key = (uint32_t)*key;
	info.timestamp_lo = (uint32_t)f->timestamp;
	info.timestamp_hi = (uint32_t)(f->timestamp >> 32);
	info.width = c->pic_w;
	info.height = c->pic_h;
	info.buf_w = c->buf_w;
	info.buf_h = c->buf_h;
	info.planes = f->planes;
	info.input_fourcc = c->input_fourcc;
	info.profile = c->profile;
	info.level = c->level;
	info.bitrate = c->bitrate;
	info.bitratemode = c->bitratemode;
	info.framerate = c->framerate;
	info.gop_size = c->gop_size;
	info.intra_period = c->intra_period;
	info.i_qp = c->i_qp;
	info.p_qp = c->p_qp;
	info.max_qp = c->max_qp;
	info.min_qp = c->min_qp;
	info.prependheader = c->prependheader;
	info.forced = f->forced;
	info.changes = f->changes;

	if (*key && c->prependheader && headers(c, rbsp, cap, out, b->size, &pos))
		goto out;
	memset(&w, 0, sizeof(w));
	w.d = rbsp;
	w.cap = cap;
	sei_info(&w, &info);
	if (w.over || nal(out, b->size, &pos, &sei_hdr, 1, rbsp, w.n))
		goto out;
	memset(&w, 0, sizeof(w));
	w.d = rbsp;
	w.cap = cap;
	if (*key)
		h264_idr(&w, c, &pic, in->idr_id);
	else
		h264_skip(&w, c, in->frame_num);
	pic_out = second ? out2 : out;
	pic_pos = second ? &pos2 : &pos;
	pic_cap = second ? second->size : b->size;
	if (w.over || nal(pic_out, pic_cap, pic_pos, *key ? &idr_hdr : &p_hdr, 1, rbsp, w.n)) {
		LOG("frame %u does not fit in %u bytes", in->frames, (unsigned)pic_cap);
		goto out;
	}
	if (n2)
		*n2 = (long)pos2;
	if (*key) {
		in->idr_id ^= 1;
		in->frame_num = 1;
		in->since_key = 1;
	} else {
		in->frame_num++;
		in->since_key++;
	}
	in->frames++;
	r = (long)pos;
out:
	free(rbsp);
	unmap(out, b->size);
	if (second)
		unmap(out2, second->size);
	for (k = 0; k < 3; k++)
		unmap(plane[k], f->size[k]);
	return r;
}

static void list_put(struct inst *in, uint64_t bs, uint64_t fb, uint32_t size, int key, int last)
{
	struct ring_input_list *l = &in->vsi->list_free;
	int32_t wr = l->write_idx;

	l->venc_bs_va_list[wr] = bs;
	l->venc_fb_va_list[wr] = fb;
	l->bs_size[wr] = size;
	l->is_key_frm[wr] = (uint32_t)key;
	l->is_last_slice[wr] = last;
	l->flags[wr] = 0;
	l->write_idx = wr == VENC_MAX_FB_NUM - 1 ? 0 : wr + 1;
	l->count++;
}

/* The hardware around a frame, as the stock daemon asks for it. */
static long with_core(struct inst *in, const struct qframe *f, const struct qbs *b, const struct qbs *second,
		      int *key, long *n2)
{
	struct venc_vcu_ipi_msg_waitisr wi;
	long n;

	if (ask_simple(in, VCU_IPIMSG_ENC_POWER_ON, MTK_VENC_CORE_0, 0)) {
		LOG("the AP did not power the core");
		return -1;
	}
	memset(&wi, 0, sizeof(wi));
	wi.h.msg_id = VCU_IPIMSG_ENC_WAIT_ISR;
	wi.h.ctx_id = in->vsi->config.ctx_id;
	wi.h.ap_inst_addr = in->vsi->config.ctx_id;
	wi.h.status = MTK_VENC_CORE_0;
	n = encode_frame(in, f, b, second, key, n2);
	if (ask(in, &wi, sizeof(wi)) < 0 || wi.timeout)
		n = -1;
	ask_simple(in, VCU_IPIMSG_ENC_POWER_OFF, MTK_VENC_CORE_0, 0);
	return n;
}

/* Another bitstream buffer from the AP (GET_BS_BUFFER): 0, or -1 when it
 * has none to give. */
static int get_bs(struct inst *in, struct qbs *b)
{
	struct venc_vcu_ipi_msg_get_bs g;

	memset(&g, 0, sizeof(g));
	g.h.msg_id = VCU_IPIMSG_ENC_GET_BS_BUFFER;
	g.h.ctx_id = in->vsi->config.ctx_id;
	g.h.ap_inst_addr = in->vsi->config.ctx_id;
	if (ask(in, &g, sizeof(g)) || !g.bs_addr)
		return -1;
	b->va = in->vsi->venc.venc_bs_va;
	b->dma = g.bs_addr;
	b->size = g.bs_size;
	return 0;
}

/* The oldest waiting frame into the oldest waiting bitstream buffer, or
 * one GET_BS_BUFFER brings. A key frame's picture goes into another
 * buffer from GET_BS_BUFFER when the AP has one: the frame comes back in
 * two pieces, the first not its last. */
static int encode_queued(struct inst *in)
{
	struct qbs b, b2;
	long n, n2 = 0;
	int key = 0, split;
	unsigned k;

	if (!in->nf)
		return 0;
	if (in->nb) {
		b = in->b[0];
		for (k = 1; k < in->nb; k++)
			in->b[k - 1] = in->b[k];
		in->nb--;
	} else if (get_bs(in, &b)) {
		LOG("no bitstream buffer for the last frames");
		return -1;
	}
	split = frame_key(in, &in->f[0]) && !get_bs(in, &b2);
	n = with_core(in, &in->f[0], &b, split ? &b2 : 0, &key, &n2);
	if (n < 0)
		return -1;
	list_put(in, b.va, in->f[0].va, (uint32_t)n, key, !split);
	if (split)
		list_put(in, b2.va, in->f[0].va, (uint32_t)n2, key, 1);
	for (k = 1; k < in->nf; k++)
		in->f[k - 1] = in->f[k];
	in->nf--;
	ask_simple(in, VCU_IPIMSG_ENC_PUT_BUFFER, 0, 0);
	return 0;
}

static int encode(struct inst *in, const struct venc_ap_ipi_msg_enc *m, struct venc_vcu_ipi_msg_enc *a)
{
	struct venc_vsi *v = in->vsi;
	struct qframe f;
	struct qbs b;
	unsigned k;
	int key = 0, n;

	if (!in->configured)
		return -1;
	memset(&f, 0, sizeof(f));
	memset(&b, 0, sizeof(b));
	b.va = v->venc.venc_bs_va;
	b.dma = v->venc.bs_dma;
	b.size = m->bs_size;
	if ((b.va != 0) != (b.dma != 0) || v->venc.bs_addr != v->venc.bs_dma)
		return -1;
	if (m->bs_mode == VENC_BS_MODE_SEQ_HDR) {
		uint8_t *out, *rbsp = malloc(4096);
		size_t pos = 0;

		out = b.dma ? map_iova(in->fd, b.dma, b.size, PROT_RW) : 0;
		n = out && rbsp ? headers(&v->config, rbsp, 4096, out, b.size, &pos) : -1;
		unmap(out, b.size);
		free(rbsp);
		if (n)
			return -1;
		list_put(in, b.va, 0, (uint32_t)pos, 0, 0);
		a->bs_size = (uint32_t)pos;
		return 0;
	}
	if (m->bs_mode == VENC_BS_MODE_FRAME) {
		if (!v->venc.venc_fb_va || !b.va || m->fb_num_planes < 1 || m->fb_num_planes > 3)
			return -1;
		f.va = v->venc.venc_fb_va;
		f.planes = m->fb_num_planes;
		f.timestamp = v->venc.timestamp;
		f.cfg = v->config;
		f.force = in->force;
		f.forced = in->forced;
		f.changes = in->changes;
		in->force = 0;
		for (k = 0; k < f.planes; k++) {
			if (v->venc.input_addr[k] != v->venc.fb_dma[k] || !v->venc.input_addr[k])
				return -1;
			f.dma[k] = v->venc.input_addr[k];
			f.size[k] = m->input_size[k];
			f.offset[k] = m->data_offset[k];
		}
		if (!async_mode) {
			n = (int)with_core(in, &f, &b, 0, &key, 0);
			if (n < 0)
				return -1;
			if (bad_entries && in->frames == 2) {
				list_put(in, 0, f.va, 0, 0, 1);
				list_put(in, VENC_MAX_FB_NUM, 0, 0, 0, 1);
			}
			list_put(in, b.va, f.va, (uint32_t)n, key, 1);
			a->bs_size = (uint32_t)n;
			a->is_key_frm = (uint32_t)key;
			return 0;
		}
		if (in->nf >= QUEUE || in->nb >= QUEUE)
			return -1;
		in->f[in->nf++] = f;
		in->b[in->nb++] = b;
		/* One frame late: the previous one now. */
		while (in->nf > 1)
			if (encode_queued(in))
				return -1;
		a->state = VEN_IPI_MSG_ENC_STATE_PART;
		return 0;
	}
	if (m->bs_mode == VENC_BS_MODE_FRAME_FINAL) {
		if (b.va && in->nb < QUEUE)
			in->b[in->nb++] = b;
		while (in->nf)
			if (encode_queued(in))
				return -1;
		return 0;
	}
	return -1;
}

static int set_param(struct inst *in, const struct venc_ap_ipi_msg_set_param *m)
{
	struct venc_vcu_config *c = &in->vsi->config;
	unsigned idc, flags;

	switch (m->param_id) {
	case VENC_SET_PARAM_ENC:
		/* The codec check, as the stock daemon asks it. */
		if (ask_simple(in, VCU_IPIMSG_ENC_CHECK_CODEC_ID, 0, VENC_H264)) {
			LOG("the AP refused H.264");
			return -1;
		}
		in->codec = VENC_H264;
		if (h264_profile(c->profile, &idc, &flags) || h264_level(c->level, &idc) || !c->pic_w || !c->pic_h ||
		    (c->pic_w | c->pic_h) & 1 || c->buf_w < c->pic_w || c->buf_h < c->pic_h ||
		    c->input_fourcc != VENC_YUV_FORMAT_NV12 ||
		    c->num_b_frame) {
			LOG("configuration refused: profile %u level %u %ux%u in %ux%u, format %u, %u B frames",
			    c->profile, c->level, c->pic_w, c->pic_h, c->buf_w, c->buf_h, c->input_fourcc,
			    c->num_b_frame);
			return -1;
		}
		in->vsi->sizeimage[0] = c->buf_w * c->buf_h;
		in->vsi->sizeimage[1] = c->buf_w * c->buf_h / 2;
		in->vsi->sync_mode = !async_mode;
		in->configured = 1;
		LOG("configured %ux%u, %s", c->pic_w, c->pic_h, async_mode ? "asynchronous" : "synchronous");
		return 0;
	case VENC_SET_PARAM_FORCE_INTRA:
		if (m->data_item != 0)
			return -1;
		in->force = 1;
		in->forced++;
		return 0;
	case VENC_SET_PARAM_ADJUST_BITRATE:
	case VENC_SET_PARAM_ADJUST_FRAMERATE:
	case VENC_SET_PARAM_GOP_SIZE:
	case VENC_SET_PARAM_INTRA_PERIOD:
	case VENC_SET_PARAM_BITRATE_MODE:
	case VENC_SET_PARAM_PREPEND_SPSPPS_TO_IDR:
		if (m->data_item != 1)
			return -1;
		if (m->param_id == VENC_SET_PARAM_ADJUST_BITRATE)
			c->bitrate = m->data[0];
		else if (m->param_id == VENC_SET_PARAM_ADJUST_FRAMERATE)
			c->framerate = m->data[0];
		else if (m->param_id == VENC_SET_PARAM_GOP_SIZE)
			c->gop_size = m->data[0];
		else if (m->param_id == VENC_SET_PARAM_INTRA_PERIOD)
			c->intra_period = m->data[0];
		else if (m->param_id == VENC_SET_PARAM_BITRATE_MODE)
			c->bitratemode = m->data[0];
		else
			c->prependheader = m->data[0];
		in->changes++;
		return 0;
	case VENC_SET_PARAM_ADJUST_MAX_QP:
	case VENC_SET_PARAM_ADJUST_MIN_QP:
		if (m->data_item != 3 || m->data[0] != m->data[1] || m->data[0] != m->data[2])
			return -1;
		if (m->param_id == VENC_SET_PARAM_ADJUST_MAX_QP)
			c->max_qp = m->data[0];
		else
			c->min_qp = m->data[0];
		in->changes++;
		return 0;
	default:
		return -1;
	}
}

static struct inst *by_vsi(uint64_t addr)
{
	unsigned k;

	for (k = 0; k < INSTS; k++)
		if (insts[k].used && (uint64_t)(uintptr_t)insts[k].vsi == addr)
			return &insts[k];
	return 0;
}

/* One message from the AP: 1 and the answer in *out, or 0. */
int fakeenc_message(int fd, const struct share_obj *msg, struct share_obj *out)
{
	const struct venc_ap_head *h = (const void *)msg->share_buf;
	union {
		struct venc_vcu_ipi_msg_init init;
		struct venc_vcu_ipi_msg_set_param set;
		struct venc_vcu_ipi_msg_enc enc;
		struct venc_vcu_ipi_query_cap_ack cap;
		struct venc_msg_head h;
	} a;
	struct inst *in;
	char v[92];
	unsigned k;

	memset(&a, 0, sizeof(a));
	a.h.ctx_id = h->ctx_id;
	if (h->msg_id == AP_IPIMSG_ENC_QUERY_CAP) {
		const struct venc_ap_ipi_query_cap *m = (const void *)msg->share_buf;

		a.h.msg_id = VCU_IPIMSG_ENC_QUERY_CAP_DONE;
		a.h.ap_inst_addr = m->h.ap_inst_addr;
		a.cap.ap_data_addr = m->ap_data_addr;
		a.cap.id = m->id;
		if (m->id == GET_PARAM_VENC_CAP_SUPPORTED_FORMATS)
			a.cap.vcu_data_addr = (uint64_t)(uintptr_t)fake_venc_formats;
		else if (m->id == GET_PARAM_VENC_CAP_FRAME_SIZES)
			a.cap.vcu_data_addr = (uint64_t)(uintptr_t)fake_venc_sizes;
		else
			a.h.status = VENC_IPI_MSG_STATUS_FAIL;
	} else if (h->msg_id == AP_IPIMSG_ENC_INIT) {
		const struct venc_ap_ipi_msg_init *m = (const void *)msg->share_buf;

		property_get("vendor.fakeenc.async", v, "0");
		async_mode = v[0] == '1';
		property_get("vendor.fakeenc.bad", v, "0");
		bad_entries = v[0] == '1';
		a.h.msg_id = VCU_IPIMSG_ENC_INIT_DONE;
		a.h.ap_inst_addr = m->h.ap_inst_addr;
		for (k = 0; k < INSTS && insts[k].used; k++)
			;
		if (k == INSTS) {
			a.h.status = VENC_IPI_MSG_STATUS_FAIL;
		} else {
			in = &insts[k];
			memset(in, 0, sizeof(*in));
			in->vsi = &fake_venc_vsi[k];
			memset(in->vsi, 0, sizeof(*in->vsi));
			in->vsi->config.ctx_id = (uint32_t)m->h.ap_inst_addr;
			in->used = 1;
			a.init.vcu_inst_addr = (uint64_t)(uintptr_t)in->vsi;
			LOG("encoder instance %u for the AP's %u", k, in->vsi->config.ctx_id);
		}
	} else if (h->msg_id >= AP_IPIMSG_ENC_SET_PARAM && h->msg_id <= AP_IPIMSG_ENC_DEINIT) {
		in = by_vsi(h->vcu_inst_addr);
		a.h.msg_id = h->msg_id == AP_IPIMSG_ENC_SET_PARAM ? VCU_IPIMSG_ENC_SET_PARAM_DONE
			     : h->msg_id == AP_IPIMSG_ENC_ENCODE  ? VCU_IPIMSG_ENC_ENCODE_DONE
								  : VCU_IPIMSG_ENC_DEINIT_DONE;
		if (!in) {
			a.h.status = VENC_IPI_MSG_STATUS_FAIL;
		} else {
			/* SET_PARAM names the AP's instance by ctx_id only. */
			a.h.ap_inst_addr = in->vsi->config.ctx_id;
			in->fd = fd;
			if (h->msg_id == AP_IPIMSG_ENC_SET_PARAM) {
				const struct venc_ap_ipi_msg_set_param *m = (const void *)msg->share_buf;

				a.set.param_id = m->param_id;
				if (set_param(in, m))
					a.h.status = VENC_IPI_MSG_STATUS_FAIL;
			} else if (h->msg_id == AP_IPIMSG_ENC_ENCODE) {
				if (encode(in, (const void *)msg->share_buf, &a.enc))
					a.h.status = VENC_IPI_MSG_STATUS_FAIL;
			} else {
				LOG("encoder instance for the AP's %u closed after %u frames", in->vsi->config.ctx_id,
				    in->frames);
				in->used = 0;
			}
		}
	} else {
		return 0;
	}
	memset(out, 0, sizeof(*out));
	out->id = IPI_VENC_COMMON;
	out->len = sizeof(a);
	memcpy(out->share_buf, &a, sizeof(a));
	return 1;
}
