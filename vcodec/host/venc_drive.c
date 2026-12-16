// SPDX-License-Identifier: GPL-2.0
/*
 * vcuhost --encode SPEC: the encoder's AP side (drivers/mtkvcu/venc_core.c,
 * the code mtkvcu runs) against the daemon, as mtkvcu will drive it for
 * the encoder MFT. SPEC is a comma-separated list of KEY=VALUE:
 *
 *   codec     VENC_H264 (13, the default) or VENC_H265 (14)
 *   size      WxH of the picture (176x144)
 *   stride    the input's luma stride in bytes (the width rounded up to 64)
 *   rows      the input's luma rows (the height rounded up to 16)
 *   planes    1 (chroma after the luma rows) or 2 (2)
 *   offset    where the picture starts in each plane (0)
 *   frames    how many frames (24)
 *   fps, period, gop, bitrate, mode, profile, level, prepend, iqp, pqp,
 *   maxqp, minqp    the configuration (30, 10, 10, 2000000, 1, 4, 9, 1,
 *             0, 0, 51, 0); profile and level as config wants them
 *   color     P:T:M:F, the colour description (none)
 *   force     K: a forced key frame before frame K (any number of these)
 *   change    K:ID:VALUE: VENC_SET_PARAM ID before frame K (any number)
 *   bsbufs    bitstream buffers going round (4), fbufs frame buffers (3)
 *   bssize    each bitstream buffer's size (enough for the PCM frames)
 *   out       a file for the stream: the header, then each frame
 *   expect    a file for what a decoder must show: each frame as the last
 *             key frame's picture, I420
 *
 * Each frame is a made-up picture; the made-up daemon (vcodec/tests/
 * fakevpud) writes its hash, the key flag and the configuration into the
 * frame's bitstream (fakeenc.h), which must be the frame sent, its key
 * flag the one the free list gives, a key frame where the configuration
 * and the forced key frames put one, and the configuration as it was
 * when the frame was sent. Every frame and bitstream buffer must come back once, the
 * header first and the frames in order, and the stream must hold the
 * parameter sets, the SEI and one picture per frame.
 */
#include "plat.h"
#include "rt.h"
#include "vcu_fake.h"
#include "venc_core.h"
#include "../tests/fakevpud/fakeenc.h"

#define MAX_FRAMES 4096
#define MAX_BUFS 16
#define MAX_EVENTS 32

struct event {
	uint32_t frame, id, value;	/* id VENC_SET_PARAM_FORCE_INTRA: value unused */
};

struct spec {
	uint32_t codec, w, h, stride, rows, planes, offset, frames;
	uint32_t fps, period, gop, bitrate, mode, profile, level, prepend, iqp, pqp, maxqp, minqp;
	int color;
	struct v4l2_mtk_color_desc cd;
	struct event ev[MAX_EVENTS];
	uint32_t nev;
	uint32_t bsbufs, fbufs, bssize;
	const char *out, *expect;
};

struct run {
	struct spec s;
	struct venc_inst in;
	int64_t timeout_ms;
	/* Frame buffers: each plane's memory and IO address, and the frame in
	 * it (or VENC_NONE). */
	uint8_t *fmem[MAX_BUFS][2];
	uint64_t fdma[MAX_BUFS][2];
	uint32_t fsize[2];
	uint32_t frame_in[MAX_BUFS];
	/* Bitstream buffers. */
	uint8_t *bmem[MAX_BUFS];
	uint64_t bdma[MAX_BUFS];
	uint32_t bs_busy;
	/* What came back, and what the stream must be. */
	uint32_t done, keys, header, header_bytes, errors;
	uint64_t bytes;
	uint32_t key_since, spares_given, split;
	/* The pieces of the frame coming back. */
	uint8_t *piece;
	size_t piece_len, piece_cap;
	uint32_t piece_frame, piece_key;
	/* The configuration as set and changed, and as it was for each
	 * frame when it went to the encoder. */
	struct fakeenc_info want;
	struct fakeenc_info *want_at;
	uint8_t *stream;
	size_t stream_len, stream_cap;
	uint8_t *last_key;	/* the picture of the last key frame, I420 */
	intptr_t expect_h;
};

static rt_lock table_lock;
static uint32_t power_ons, power_offs;

static int hw_lock(void *ctx, uint32_t instance, unsigned core)
{
	(void)ctx, (void)instance, (void)core;
	__atomic_add_fetch(&power_ons, 1, __ATOMIC_RELAXED);
	return 0;
}

static int hw_unlock(void *ctx, uint32_t instance, unsigned core)
{
	(void)ctx, (void)instance, (void)core;
	__atomic_add_fetch(&power_offs, 1, __ATOMIC_RELAXED);
	return 0;
}

/* No encoder here: its interrupt is taken to have come. */
static int wait_irq(void *ctx, uint32_t owner, unsigned core, unsigned timeout_ms, uint32_t *irq_status)
{
	(void)owner;
	(void)ctx, (void)core, (void)timeout_ms;
	*irq_status = 1;
	return 0;
}

static void table_take(void *ctx)
{
	(void)ctx;
	rt_lock_take(&table_lock);
}

static void table_give(void *ctx)
{
	(void)ctx;
	rt_lock_give(&table_lock);
}

static void pause_ms(void *ctx)
{
	(void)ctx;
	plat_sleep_ns(1000000);
}

static const struct venc_core_ops ops = { hw_lock, hw_unlock, wait_irq, table_take, table_give, pause_ms };

static uint32_t fnv(uint32_t h, const uint8_t *p, size_t n)
{
	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static int num(const char *v, uint32_t *out)
{
	uint64_t x = 0;

	if (!*v)
		return -1;
	for (; *v >= '0' && *v <= '9'; v++)
		x = x * 10 + (uint64_t)(*v - '0');
	if (*v || x > 0xFFFFFFFFu)
		return -1;
	*out = (uint32_t)x;
	return 0;
}

/* "A:B:..." into n numbers. */
static int nums(const char *v, uint32_t *out, unsigned n)
{
	char part[16];
	unsigned k, i;

	for (k = 0; k < n; k++) {
		for (i = 0; *v && *v != ':' && i + 1 < sizeof(part); v++)
			part[i++] = *v;
		part[i] = 0;
		if (num(part, &out[k]) || (k + 1 < n ? *v != ':' : *v != 0))
			return -1;
		if (*v)
			v++;
	}
	return 0;
}

static int parse(const char *spec, struct spec *s)
{
	char key[16], val[512];
	uint32_t t[4];
	unsigned i;

	memset(s, 0, sizeof(*s));
	s->codec = VENC_H264;
	s->w = 176;
	s->h = 144;
	s->planes = 2;
	s->frames = 24;
	s->fps = 30;
	s->period = s->gop = 10;
	s->bitrate = 2000000;
	s->mode = VENC_RC_CBR;
	s->profile = 4;
	s->level = 9;
	s->prepend = 1;
	s->maxqp = 51;
	s->bsbufs = 4;
	s->fbufs = 3;
	while (*spec) {
		for (i = 0; *spec && *spec != '=' && i + 1 < sizeof(key); spec++)
			key[i++] = *spec;
		key[i] = 0;
		if (*spec++ != '=')
			return -1;
		for (i = 0; *spec && *spec != ',' && i + 1 < sizeof(val); spec++)
			val[i++] = *spec;
		val[i] = 0;
		if (*spec == ',')
			spec++;
		if (!strcmp(key, "size")) {
			char *x = strchr(val, 'x');

			if (!x)
				return -1;
			*x = 0;
			if (num(val, &s->w) || num(x + 1, &s->h))
				return -1;
		} else if (!strcmp(key, "color")) {
			if (nums(val, t, 4))
				return -1;
			s->color = 1;
			s->cd.color_primaries = t[0];
			s->cd.transform_character = t[1];
			s->cd.matrix_coeffs = t[2];
			s->cd.full_range = t[3];
		} else if (!strcmp(key, "force") || !strcmp(key, "change")) {
			if (s->nev == MAX_EVENTS)
				return -1;
			if (key[0] == 'f') {
				if (num(val, &t[0]))
					return -1;
				t[1] = VENC_SET_PARAM_FORCE_INTRA;
				t[2] = 0;
			} else if (nums(val, t, 3)) {
				return -1;
			}
			s->ev[s->nev].frame = t[0];
			s->ev[s->nev].id = t[1];
			s->ev[s->nev].value = t[2];
			s->nev++;
		} else if (!strcmp(key, "out")) {
			s->out = rt_strdup(val);
		} else if (!strcmp(key, "expect")) {
			s->expect = rt_strdup(val);
		} else {
			static const struct {
				const char *k;
				size_t off;
			} keys[] = {
				{ "codec", __builtin_offsetof(struct spec, codec) },
				{ "stride", __builtin_offsetof(struct spec, stride) },
				{ "rows", __builtin_offsetof(struct spec, rows) },
				{ "planes", __builtin_offsetof(struct spec, planes) },
				{ "offset", __builtin_offsetof(struct spec, offset) },
				{ "frames", __builtin_offsetof(struct spec, frames) },
				{ "fps", __builtin_offsetof(struct spec, fps) },
				{ "period", __builtin_offsetof(struct spec, period) },
				{ "gop", __builtin_offsetof(struct spec, gop) },
				{ "bitrate", __builtin_offsetof(struct spec, bitrate) },
				{ "mode", __builtin_offsetof(struct spec, mode) },
				{ "profile", __builtin_offsetof(struct spec, profile) },
				{ "level", __builtin_offsetof(struct spec, level) },
				{ "prepend", __builtin_offsetof(struct spec, prepend) },
				{ "iqp", __builtin_offsetof(struct spec, iqp) },
				{ "pqp", __builtin_offsetof(struct spec, pqp) },
				{ "maxqp", __builtin_offsetof(struct spec, maxqp) },
				{ "minqp", __builtin_offsetof(struct spec, minqp) },
				{ "bsbufs", __builtin_offsetof(struct spec, bsbufs) },
				{ "fbufs", __builtin_offsetof(struct spec, fbufs) },
				{ "bssize", __builtin_offsetof(struct spec, bssize) },
			};

			for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
				if (!strcmp(key, keys[i].k))
					break;
			if (i == sizeof(keys) / sizeof(keys[0]) || num(val, (uint32_t *)((char *)s + keys[i].off)))
				return -1;
		}
	}
	if (!s->stride)
		s->stride = (s->w + 63) & ~63u;
	if (!s->rows)
		s->rows = (s->h + 15) & ~15u;
	if (!s->bssize)
		s->bssize = ((s->w + 15) / 16) * ((s->h + 15) / 16) * 400 + 4096;
	if (!s->w || !s->h || s->w > 4096 || s->h > 4096 || s->stride < s->w || s->rows < s->h ||
	    s->planes < 1 || s->planes > 2 || s->frames > MAX_FRAMES || s->bsbufs < 1 || s->bsbufs > MAX_BUFS ||
	    s->fbufs < 1 || s->fbufs > MAX_BUFS)
		return -1;
	return 0;
}

static void fail(struct run *r, const char *what, uint32_t frame, long long a, long long b)
{
	if (r->errors++ < 8)
		rt_logf("RESULT encode: %s (frame %u: %lld, %lld)", what, frame, a, b);
}

/* Frame k's picture: luma and interleaved chroma, each a pattern that
 * moves from frame to frame. */
static uint8_t pix(uint32_t k, uint32_t x, uint32_t y, uint32_t c)
{
	switch (c) {
	case 0:
		return (uint8_t)(x * 3 + y * 2 + k * 5 + ((x ^ y) & 8) * 4);
	case 1:
		return (uint8_t)(64 + x * 2 + k * 7);
	default:
		return (uint8_t)(192 - y * 2 + k * 11);
	}
}

static void load(struct run *r, uint32_t f, uint32_t k)
{
	const struct spec *s = &r->s;
	uint8_t *y = r->fmem[f][0] + s->offset;
	uint8_t *uv = s->planes > 1 ? r->fmem[f][1] + s->offset : y + (size_t)s->stride * s->rows;
	uint32_t i, j, h = 2166136261u;

	for (j = 0; j < s->h; j++) {
		for (i = 0; i < s->w; i++)
			y[(size_t)j * s->stride + i] = pix(k, i, j, 0);
		h = fnv(h, y + (size_t)j * s->stride, s->w);
	}
	for (j = 0; j < s->h / 2; j++) {
		for (i = 0; i < s->w / 2; i++) {
			uv[(size_t)j * s->stride + 2 * i] = pix(k, i, j, 1);
			uv[(size_t)j * s->stride + 2 * i + 1] = pix(k, i, j, 2);
		}
		h = fnv(h, uv + (size_t)j * s->stride, s->w);
	}
	r->frame_in[f] = k;
	/* What the encoder must report for it. */
	r->want_at[k] = r->want;
	r->want_at[k].frame = k;
	r->want_at[k].hash = h;
	r->want_at[k].timestamp_lo = k * 1000u + 7;
	r->want_at[k].timestamp_hi = k;
}

/* NAL units of a bitstream: their types (H.264 one byte, HEVC two), and
 * the made-up encoder's SEI if there is one. */
struct nals {
	uint32_t types[16];
	unsigned n, info_found;
	struct fakeenc_info info;
};

static void read_sei(const uint8_t *p, size_t n, int hevc, struct nals *o)
{
	static const uint8_t uuid[16] = FAKEENC_UUID;
	uint8_t rbsp[256];
	size_t i, m = 0;
	unsigned zeros = 0, type = 0, size = 0, k;
	const uint8_t *q;

	for (i = hevc ? 2 : 1; i < n && m < sizeof(rbsp); i++) {
		if (zeros >= 2 && p[i] == 3) {
			zeros = 0;
			continue;
		}
		rbsp[m++] = p[i];
		zeros = p[i] ? 0 : zeros + 1;
	}
	q = rbsp;
	while (q < rbsp + m && *q == 0xFF)
		type += *q++;
	if (q < rbsp + m)
		type += *q++;
	while (q < rbsp + m && *q == 0xFF)
		size += *q++;
	if (q < rbsp + m)
		size += *q++;
	if (type != 5 || size < 16 + sizeof(o->info) || (size_t)(rbsp + m - q) < size || memcmp(q, uuid, 16))
		return;
	q += 16;
	for (k = 0; k < FAKEENC_INFO_WORDS; k++, q += 4)
		((uint32_t *)&o->info)[k] = (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
	o->info_found = 1;
}

static void scan(const uint8_t *b, size_t n, int hevc, struct nals *o)
{
	size_t i = 0, start, end;

	memset(o, 0, sizeof(*o));
	for (;;) {
		while (i + 3 <= n && !(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1))
			i++;
		if (i + 3 > n)
			return;
		start = i += 3;
		while (i + 3 <= n && !(b[i] == 0 && b[i + 1] == 0 && (b[i + 2] == 1 || b[i + 2] == 0)))
			i++;
		end = i + 3 <= n ? i : n;
		if (start < end && o->n < 16) {
			uint32_t t = hevc ? (b[start] >> 1) & 0x3F : b[start] & 0x1F;

			o->types[o->n++] = t;
			if (t == (hevc ? 39u : 6u))
				read_sei(b + start, end - start, hevc, o);
		}
	}
}

static int append(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *b, size_t n)
{
	if (*len + n > *cap) {
		size_t c = (*len + n) * 2;
		uint8_t *d = rt_realloc(*buf, c);

		if (!d)
			return -1;
		*buf = d;
		*cap = c;
	}
	memcpy(*buf + *len, b, n);
	*len += n;
	return 0;
}

/* The picture of frame k, I420, as a decoder must show it. */
static void picture(const struct run *r, uint32_t k, uint8_t *out)
{
	const struct spec *s = &r->s;
	uint8_t *u = out + (size_t)s->w * s->h, *v = u + (size_t)(s->w / 2) * (s->h / 2);
	uint32_t i, j;

	for (j = 0; j < s->h; j++)
		for (i = 0; i < s->w; i++)
			out[(size_t)j * s->w + i] = pix(k, i, j, 0);
	for (j = 0; j < s->h / 2; j++)
		for (i = 0; i < s->w / 2; i++) {
			u[(size_t)j * (s->w / 2) + i] = pix(k, i, j, 1);
			v[(size_t)j * (s->w / 2) + i] = pix(k, i, j, 2);
		}
}

/* A finished bitstream off the instance's list: the header, or a frame
 * or a piece of one (a frame is done with its last piece). */
static void collect_one(struct run *r, const struct venc_done *d)
{
	const struct spec *s = &r->s;
	int hevc = s->codec == VENC_H265;
	size_t isz = (size_t)s->w * s->h * 3 / 2;
	uint32_t k = r->done, t;
	struct fakeenc_info *w;
	struct nals o;
	unsigned i;
	int has_ps = 0, has_pic = 0, key;

	if (d->bs >= s->bsbufs || !(r->bs_busy & (1u << d->bs))) {
		fail(r, "a bitstream buffer the AP did not give", k, d->bs, r->bs_busy);
		return;
	}
	r->bs_busy &= ~(1u << d->bs);
	if (d->bytes > s->bssize) {
		fail(r, "more bytes than the bitstream buffer holds", k, d->bytes, s->bssize);
		return;
	}
	if (append(&r->stream, &r->stream_len, &r->stream_cap, r->bmem[d->bs], d->bytes))
		r->errors++;
	if (d->frame != VENC_NONE) {
		r->bytes += d->bytes;
		if (r->piece_len && (d->frame != r->piece_frame || d->key != r->piece_key))
			fail(r, "pieces of two frames, or with two key flags", k, d->frame, r->piece_frame);
		if (append(&r->piece, &r->piece_len, &r->piece_cap, r->bmem[d->bs], d->bytes))
			r->errors++;
		r->piece_frame = d->frame;
		r->piece_key = d->key;
		if (!d->last)
			return;
		r->split += r->piece_len != d->bytes;
		scan(r->piece, r->piece_len, hevc, &o);
		r->piece_len = 0;
	} else {
		scan(r->bmem[d->bs], d->bytes, hevc, &o);
	}
	for (i = 0; i < o.n; i++) {
		t = o.types[i];
		has_ps |= hevc ? t == 33 : t == 7;
		has_pic |= hevc ? t < 32 : t == 1 || t == 5;
	}
	if (d->frame == VENC_NONE && !r->header) {
		/* The header: the parameter sets and nothing else. */
		r->header = 1;
		r->header_bytes = d->bytes;
		if (!has_ps || has_pic || o.info_found || d->key)
			fail(r, "the header is not the parameter sets alone", 0, o.n, d->key);
		return;
	}
	if (!r->header) {
		fail(r, "a frame before the header", k, d->frame, 0);
		return;
	}
	if (d->frame >= s->fbufs || r->frame_in[d->frame] != k) {
		fail(r, "a frame back out of order or not the AP's", k, d->frame,
		     d->frame < s->fbufs ? r->frame_in[d->frame] : VENC_NONE);
		return;
	}
	r->frame_in[d->frame] = VENC_NONE;
	if (!o.info_found || !has_pic) {
		fail(r, "the frame's bitstream holds no picture or no SEI", k, o.n, has_pic);
		return;
	}
	r->done++;
	/* Where the key frames must fall: the first, every period frames
	 * after the last, and each forced one. */
	w = &r->want_at[k];
	key = k == 0 || w->forced != r->want_at[k - 1].forced || (w->intra_period && r->key_since >= w->intra_period);
	if ((uint32_t)key != o.info.key || o.info.key != d->key)
		fail(r, "a key frame where none belongs, or none where one does", k, o.info.key, d->key);
	r->key_since = d->key ? 1 : r->key_since + 1;
	r->keys += d->key;
	if (d->key) {
		if (s->prepend && !has_ps)
			fail(r, "a key frame without the parameter sets", k, o.n, 0);
		picture(r, k, r->last_key);
	}
	w->key = o.info.key;
	if (memcmp(&o.info, w, sizeof(o.info))) {
		const uint32_t *a = (const uint32_t *)&o.info, *b = (const uint32_t *)w;

		for (i = 0; i < FAKEENC_INFO_WORDS && a[i] == b[i]; i++)
			;
		fail(r, "the encoder read another frame or configuration (word, got, wanted)", k, i * 1000 + a[i],
		     b[i]);
	}
	if (r->expect_h >= 0 && plat_write(r->expect_h, r->last_key, isz) != (int64_t)isz)
		r->errors++;
}

static void collect(struct run *r)
{
	struct venc_done d;

	while (venc_inst_take(&r->in, &d))
		collect_one(r, &d);
}

static int free_bs(struct run *r)
{
	uint32_t b;

	for (b = 0; b < r->s.bsbufs; b++)
		if (!(r->bs_busy & (1u << b)))
			return (int)b;
	return -1;
}

static int free_frame(struct run *r)
{
	uint32_t f;

	for (f = 0; f < r->s.fbufs; f++)
		if (r->frame_in[f] == VENC_NONE)
			return (int)f;
	return -1;
}

static struct venc_bs bs_of(const struct run *r, uint32_t b);

/* An asynchronous encoder may ask for a bitstream buffer at any time:
 * one is always waiting for it. */
static void spare(struct run *r)
{
	struct venc_bs b;
	int bi;

	if (r->in.sync || r->in.spares)
		return;
	bi = free_bs(r);
	if (bi < 0)
		return;
	b = bs_of(r, (uint32_t)bi);
	if (venc_inst_give_bs(&r->in, &b)) {
		fail(r, "a spare bitstream buffer refused", r->done, (uint32_t)bi, 0);
		return;
	}
	r->bs_busy |= 1u << bi;
	r->spares_given++;
}

static struct venc_bs bs_of(const struct run *r, uint32_t b)
{
	struct venc_bs x;

	x.index = b;
	x.dma = r->bdma[b];
	x.size = r->s.bssize;
	return x;
}

/* The changes before frame k: as the stock driver sends them, and what
 * the encoder must then report. */
static void events(struct run *r, uint32_t k)
{
	unsigned i;
	int e;

	for (i = 0; i < r->s.nev; i++) {
		const struct event *v = &r->s.ev[i];

		if (v->frame != k)
			continue;
		e = venc_inst_set_param(&r->in, v->id, v->value, r->timeout_ms);
		if (e) {
			fail(r, "AP_IPIMSG_ENC_SET_PARAM failed", k, v->id, e);
			continue;
		}
		switch (v->id) {
		case VENC_SET_PARAM_FORCE_INTRA:
			r->want.forced++;
			continue;
		case VENC_SET_PARAM_ADJUST_BITRATE:
			r->want.bitrate = v->value;
			break;
		case VENC_SET_PARAM_ADJUST_FRAMERATE:
			r->want.framerate = v->value;
			break;
		case VENC_SET_PARAM_GOP_SIZE:
			r->want.gop_size = v->value;
			break;
		case VENC_SET_PARAM_INTRA_PERIOD:
			r->want.intra_period = v->value;
			break;
		case VENC_SET_PARAM_BITRATE_MODE:
			r->want.bitratemode = v->value;
			break;
		case VENC_SET_PARAM_PREPEND_SPSPPS_TO_IDR:
			r->want.prependheader = v->value;
			break;
		case VENC_SET_PARAM_ADJUST_MAX_QP:
			r->want.max_qp = v->value;
			break;
		case VENC_SET_PARAM_ADJUST_MIN_QP:
			r->want.min_qp = v->value;
			break;
		default:
			break;
		}
		r->want.changes++;
	}
}

static int setup(struct run *r)
{
	const struct spec *s = &r->s;
	uint32_t f, p;

	r->fsize[0] = s->offset + s->stride * s->rows + (s->planes > 1 ? 0 : s->stride * s->rows / 2);
	r->fsize[1] = s->planes > 1 ? s->offset + s->stride * s->rows / 2 : 0;
	for (f = 0; f < s->fbufs; f++) {
		for (p = 0; p < s->planes; p++) {
			r->fmem[f][p] = vcu_fake_alloc(r->fsize[p], &r->fdma[f][p]);
			if (!r->fmem[f][p])
				return -1;
		}
		r->frame_in[f] = VENC_NONE;
	}
	for (f = 0; f < s->bsbufs; f++) {
		r->bmem[f] = vcu_fake_alloc(s->bssize, &r->bdma[f]);
		if (!r->bmem[f])
			return -1;
	}
	r->last_key = rt_calloc(1, (size_t)s->w * s->h * 3 / 2);
	r->want_at = rt_calloc(s->frames ? s->frames : 1, sizeof(*r->want_at));
	return r->last_key && r->want_at ? 0 : -1;
}

static void want_config(struct run *r)
{
	const struct spec *s = &r->s;
	struct fakeenc_info *w = &r->want;

	memset(w, 0, sizeof(*w));
	w->magic = FAKEENC_MAGIC;
	w->width = s->w;
	w->height = s->h;
	w->buf_w = s->stride;
	w->buf_h = s->rows;
	w->planes = s->planes;
	w->input_fourcc = VENC_YUV_FORMAT_NV12;
	w->profile = s->profile;
	w->level = s->level;
	w->bitrate = s->bitrate;
	w->bitratemode = s->mode;
	w->framerate = s->fps;
	w->gop_size = s->gop;
	w->intra_period = s->period;
	w->i_qp = s->iqp;
	w->p_qp = s->pqp;
	w->max_qp = s->maxqp;
	w->min_qp = s->minqp;
	w->prependheader = s->prepend;
}

static int write_file(const char *path, const uint8_t *d, size_t n)
{
	intptr_t h = plat_open(path, PLAT_O_WRONLY | PLAT_O_CREAT | PLAT_O_TRUNC);
	int ok;

	if (h < 0)
		return -1;
	ok = plat_write(h, d, n) == (int64_t)n;
	plat_close(h);
	return ok ? 0 : -1;
}

int venc_drive(const char *spec, int64_t timeout_ms)
{
	static struct run R;
	static struct venc_core E;
	struct run *r = &R;
	const struct spec *s = &r->s;
	struct vcu_run_msg hello;
	struct venc_param p;
	struct venc_frame fr;
	struct venc_bs b;
	uint32_t k;
	int e, f, bi;

	r->timeout_ms = timeout_ms;
	r->expect_h = -1;
	if (parse(spec, &r->s)) {
		rt_logf("RESULT encode: %s is not an encode spec", spec);
		return 1;
	}
	if (vcu_fake_wait_run(timeout_ms, &hello)) {
		rt_logf("RESULT the daemon did not say hello (IPI_VCU_INIT) in %lld ms", (long long)timeout_ms);
		return 1;
	}
	if (setup(r))
		return 1;
	venc_core_init(&E, vcu_fake_core(), &ops, 0);
	e = venc_inst_open(&E, &r->in, s->codec, timeout_ms);
	if (e) {
		rt_logf("RESULT encode failed: AP_IPIMSG_ENC_INIT gave %d (daemon status %d)", e, r->in.failure);
		return 1;
	}
	memset(&p, 0, sizeof(p));
	p.input_fourcc = VENC_YUV_FORMAT_NV12;
	p.profile = s->profile;
	p.level = s->level;
	p.width = s->w;
	p.height = s->h;
	p.buf_width = s->stride;
	p.buf_height = s->rows;
	p.framerate = s->fps;
	p.gop_size = s->gop;
	p.intra_period = s->period;
	p.bitrate = s->bitrate;
	p.bitratemode = s->mode;
	p.i_qp = s->iqp;
	p.p_qp = s->pqp;
	p.max_qp = s->maxqp;
	p.min_qp = s->minqp;
	p.prependheader = s->prepend;
	p.color_desc = s->color ? &s->cd : 0;
	e = venc_inst_configure(&r->in, &p, timeout_ms);
	if (e) {
		rt_logf("RESULT encode failed: VENC_SET_PARAM_ENC gave %d (codec checks refused %u)", e,
			r->in.codec_refused);
		venc_inst_close(&r->in, timeout_ms);
		return 1;
	}
	if (r->in.sizeimage[0] < s->stride * s->h ||
	    (s->planes > 1 && r->in.sizeimage[1] < s->stride * s->h / 2))
		fail(r, "the daemon asks for larger input planes", 0, r->in.sizeimage[0], r->in.sizeimage[1]);
	want_config(r);
	if (s->expect) {
		r->expect_h = plat_open(s->expect, PLAT_O_WRONLY | PLAT_O_CREAT | PLAT_O_TRUNC);
		if (r->expect_h < 0)
			return 1;
	}

	b = bs_of(r, 0);
	r->bs_busy |= 1;
	e = venc_inst_encode(&r->in, VENC_BS_MODE_SEQ_HDR, 0, &b, timeout_ms);
	if (e)
		fail(r, "the header (VENC_BS_MODE_SEQ_HDR) failed", 0, e, 0);
	collect(r);
	if (!r->header)
		fail(r, "no header came back", 0, r->bs_busy, 0);

	for (k = 0; k < s->frames && !r->errors; k++) {
		f = free_frame(r);
		if (f < 0) {
			fail(r, "the encoder holds every frame buffer", k, (long long)r->in.frames_out, 0);
			break;
		}
		events(r, k);
		load(r, (uint32_t)f, k);
		spare(r);
		bi = free_bs(r);
		if (bi < 0) {
			fail(r, "the encoder holds every bitstream buffer", k, r->bs_busy, 0);
			r->frame_in[f] = VENC_NONE;
			break;
		}
		memset(&fr, 0, sizeof(fr));
		fr.index = (uint32_t)f;
		fr.planes = s->planes;
		fr.dma[0] = r->fdma[f][0];
		fr.dma[1] = r->fdma[f][1];
		fr.size[0] = r->fsize[0];
		fr.size[1] = r->fsize[1];
		fr.offset[0] = fr.offset[1] = s->offset;
		fr.timestamp = (uint64_t)k << 32 | (k * 1000u + 7);
		b = bs_of(r, (uint32_t)bi);
		r->bs_busy |= 1u << bi;
		e = venc_inst_encode(&r->in, VENC_BS_MODE_FRAME, &fr, &b, timeout_ms);
		if (e) {
			fail(r, "AP_IPIMSG_ENC_ENCODE failed", k, e, r->in.failure);
			r->frame_in[f] = VENC_NONE;
			r->bs_busy &= ~(1u << bi);
			break;
		}
		collect(r);
	}
	/* The end: an asynchronous encoder gives back what it still has. */
	spare(r);
	e = venc_inst_encode(&r->in, VENC_BS_MODE_FRAME_FINAL, 0, 0, timeout_ms);
	if (e)
		fail(r, "the end of the stream (VENC_BS_MODE_FRAME_FINAL) failed", k, e, 0);
	collect(r);
	if (!r->errors && r->done != s->frames)
		fail(r, "frames did not come back", r->done, s->frames, 0);
	if (!r->errors && (r->in.frames_out || r->in.bs_out))
		fail(r, "the encoder still has buffers", r->done, (long long)r->in.frames_out,
		     (long long)r->in.bs_out);
	e = venc_inst_close(&r->in, timeout_ms);
	if (e)
		fail(r, "AP_IPIMSG_ENC_DEINIT failed", r->done, e, 0);
	if (r->expect_h >= 0)
		plat_close(r->expect_h);
	if (s->out && write_file(s->out, r->stream, r->stream_len))
		r->errors++;
	rt_logf("RESULT encode %s: %u frames, %u key, header %u bytes, %llu bytes of frames, %s",
		s->codec == VENC_H265 ? "HEVC" : "H.264", r->done, r->keys, r->header_bytes,
		(unsigned long long)r->bytes, r->in.sync ? "synchronous" : "asynchronous");
	rt_logf("RESULT encode requests: %u power on, %u off, %u interrupts, %u put buffer, %u spares taken, "
		"%u frames in pieces, %u codec checks refused, %u list entries not used",
		power_ons, power_offs, E.irq_waits, r->in.puts, r->spares_given - r->in.spares, r->split,
		r->in.codec_refused, r->in.bad);
	return r->errors ? 1 : 0;
}
