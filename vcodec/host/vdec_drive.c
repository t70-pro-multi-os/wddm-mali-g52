// SPDX-License-Identifier: GPL-2.0
/*
 * vcuhost --decode PLAN: the decoder's AP side (drivers/mtkvcu/vdec_core.c,
 * the code mtkvcu runs) against the daemon, as mtkvcu will drive it for a
 * DXVA decoder. The plan is what the UMD's backend sends for each picture
 * of a stream (tests/mtkvdec-host --plan writes it from DXVA):
 *
 *   "MTKVDEC1", u32 pictures, then for each picture
 *   u32 surface   the DXVA surface the picture goes into (CurrPic)
 *   u32 refs      bit s: surface s is one of the picture's references
 *   u32 bytes     and the access unit: the rebuilt sets when they
 *                 changed, then the picture's slices (a VP9 frame
 *                 as it came)
 *
 * all little-endian. One decoder instance, opened for H.264 or, with
 * --codec, another (one the decoder must refuse, HEVC or VP9), one
 * bitstream buffer and a frame buffer per surface and spare used, sized
 * from the decoder's answer to the first access unit with no frame buffer
 * (VDEC_RES_CHANGE). After each picture the display list must hold that
 * picture's frame (the rebuilt sets ask for no reordering; a hidden VP9
 * frame is not displayed, and its frame is checked where it is), and the
 * frames the decoder still holds (not yet on the free list) must be exactly
 * the next picture's references (for VP9 its reference slots); for HEVC,
 * whose pictures drop frames when they start, they must include the next
 * picture's references and be among this one's and itself. A frame buffer
 * is never decoded into while the decoder holds it: an H.264 or VP9 picture
 * whose surface the decoder holds is an error, an HEVC one goes into a
 * spare frame buffer and is copied into its surface once the decoder gives
 * the surface back, which must be during that decode
 * (video/mtk/mtk_vdec_frames.h, as the backend does). A flush at the end
 * gives every frame back.
 *
 * With the made-up daemon (vcodec/tests/fakevpud) each frame also names
 * the picture decoded into it and the hash of its bitstream, which must
 * be the access unit sent.
 */
#include "plat.h"
#include "rt.h"
#include "vcu_fake.h"
#include "vdec_core.h"
#include "../tests/fakevpud/fakedec.h"
#include "../../video/mtk/mtk_vdec_frames.h"

struct pic {
	uint32_t surface, refs, len;
	const uint8_t *au;
};

static rt_lock table_lock;
static uint32_t locks, unlocks;

static int hw_lock(void *ctx, uint32_t instance, unsigned hw, int power_only)
{
	(void)ctx, (void)instance, (void)hw, (void)power_only;
	__atomic_add_fetch(&locks, 1, __ATOMIC_RELAXED);
	return 0;
}

static int hw_unlock(void *ctx, uint32_t instance, unsigned hw, int power_only)
{
	(void)ctx, (void)instance, (void)hw, (void)power_only;
	__atomic_add_fetch(&unlocks, 1, __ATOMIC_RELAXED);
	return 0;
}

/* No decoder here: its interrupt is taken to have come. */
static int wait_irq(void *ctx, uint32_t owner, unsigned hw, unsigned timeout_ms)
{
	(void)owner;
	(void)ctx, (void)hw, (void)timeout_ms;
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

static const struct vdec_core_ops ops = { hw_lock, hw_unlock, wait_irq, table_take, table_give, pause_ms };

static uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t fnv1a(const uint8_t *p, size_t n)
{
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

/* A file of the host's, not of the daemon's root. */
static uint8_t *host_file(const char *path, size_t *len)
{
	intptr_t h = plat_open(path, PLAT_O_RDONLY);
	int64_t size, r;
	size_t got = 0;
	uint8_t *d;

	if (h < 0)
		return 0;
	size = plat_file_size(h);
	d = size >= 0 && size <= (256 << 20) ? plat_map((size_t)size + 1, PLAT_R | PLAT_W) : 0;
	while (d && got < (size_t)size && (r = plat_read(h, d + got, (size_t)size - got)) > 0)
		got += (size_t)r;
	plat_close(h);
	if (!d || got != (size_t)size)
		return 0;
	*len = got;
	return d;
}

static struct pic *read_plan(const char *path, uint32_t *count, uint32_t *max_len)
{
	size_t len, off = 12;
	uint8_t *d = host_file(path, &len);
	struct pic *p;
	uint32_t n, i;

	if (!d || len < 12 || memcmp(d, "MTKVDEC1", 8)) {
		rt_logf("RESULT decode: %s is not a plan", path);
		return 0;
	}
	n = le32(d + 8);
	p = rt_calloc(n ? n : 1, sizeof(*p));
	if (!p)
		return 0;
	*max_len = 0;
	for (i = 0; i < n; i++) {
		if (len - off < 12 || le32(d + off + 8) > len - off - 12) {
			rt_logf("RESULT decode: %s ends inside picture %u", path, i);
			return 0;
		}
		p[i].surface = le32(d + off);
		p[i].refs = le32(d + off + 4);
		p[i].len = le32(d + off + 8);
		p[i].au = d + off + 12;
		off += 12 + p[i].len;
		if (p[i].surface >= MTK_VDEC_SURFACES || !p[i].len) {
			rt_logf("RESULT decode: picture %u of %s names surface %u, %u bytes", i, path,
				p[i].surface, p[i].len);
			return 0;
		}
		if (p[i].len > *max_len)
			*max_len = p[i].len;
	}
	*count = n;
	return p;
}

struct run {
	struct vdec_inst in;
	struct pic *pic;
	uint32_t pics;
	uint8_t *bs;
	struct vdec_bs b;
	struct vdec_pic_info info;
	uint8_t *fb_va[MTK_VDEC_FRAMES];
	struct vdec_frame fb[MTK_VDEC_FRAMES];
	MtkVdecFrames frames;
	uint32_t cur;			/* the frame buffer of the picture being decoded */
	uint32_t shown, freed, fakes, spares, copies;
	uint32_t errors;
	int64_t timeout_ms;
};

static void fail(struct run *r, const char *what, uint32_t i, uint32_t a, uint32_t b)
{
	if (!r->errors++)
		rt_logf("RESULT decode failed at picture %u: %s (0x%x, 0x%x)", i, what, a, b);
}

/* The made-up decoder's account of what went into frame buffer s;
 * counted unless it is a copy. */
static void check_frame(struct run *r, uint32_t i, uint32_t s, int copy)
{
	struct fakedec_frame f, c;

	if (s >= MTK_VDEC_FRAMES || !r->fb_va[s])
		return;		/* not a frame buffer the AP gave: failed by the caller */
	memcpy(&f, r->fb_va[s], sizeof(f));
	memcpy(&c, r->fb_va[s] + r->info.fb_sz[0], sizeof(c));
	if (f.magic != FAKEDEC_MAGIC)
		return;
	r->fakes += !copy;
	if (memcmp(&f, &c, sizeof(f)))
		fail(r, "the second plane is not where the frame buffer's is", i, c.magic, c.decode_index);
	if (f.decode_index != i)
		fail(r, "the frame holds another picture", i, f.decode_index, s);
	if (f.hash != fnv1a(r->pic[i].au, r->pic[i].len))
		fail(r, "the decoder read other bytes than the access unit", i, f.hash,
		     fnv1a(r->pic[i].au, r->pic[i].len));
}

/* What came back on the lists after picture i (or the flush). */
static void collect(struct run *r, uint32_t i, int flush)
{
	struct vdec_fb_entry e;
	uint32_t s;

	while (vdec_inst_take_bs(&r->in, &s))
		if (s != r->b.index)
			fail(r, "the decoder released another bitstream", i, s, r->b.index);
	while (vdec_inst_take(&r->in, 1, &e)) {
		s = (uint32_t)e.vdec_fb_va - 1;
		if (flush || s != r->cur)
			fail(r, "a frame on the display list that is not the picture\x27s", i, s, r->cur);
		else
			r->shown++;
		if (!flush)
			check_frame(r, i, s, 0);
	}
	while (vdec_inst_take(&r->in, 0, &e)) {
		s = (uint32_t)e.vdec_fb_va - 1;
		if (mtk_vdec_frames_back(&r->frames, s)) {
			fail(r, "a frame on the free list the decoder did not hold", i, s, (uint32_t)r->frames.held);
			continue;
		}
		r->freed++;
	}
}

/* Whether a VP9 frame is shown: show_existing_frame or show_frame, in the
 * first byte after the frame marker and profile (6.2). */
static int vp9_shown(const uint8_t *f, uint32_t len)
{
	unsigned profile, pos;

	if (!len)
		return 1;
	profile = ((f[0] >> 5) & 1u) | (((f[0] >> 4) & 1u) << 1);
	pos = 4 + (profile == 3);
	if ((f[0] >> (7 - pos)) & 1u)
		return 1;
	pos += 2;
	return (f[0] >> (7 - pos)) & 1u;
}

/* The spares' pictures whose surfaces the decoder gave back: copied, as
 * the backend copies them before the application reads the surface. */
static void copy_spares(struct run *r, uint32_t i)
{
	uint32_t spare, surface;

	while (mtk_vdec_frames_copy(&r->frames, &spare, &surface)) {
		memcpy(r->fb_va[surface], r->fb_va[spare], (size_t)r->info.fb_sz[0] + r->info.fb_sz[1]);
		check_frame(r, i, surface, 1);
		r->copies++;
	}
	if (r->frames.pending)
		fail(r, "a surface a spare is copied into is still held by the decoder", i,
		     (uint32_t)(r->frames.pending >> MTK_VDEC_SURFACES), (uint32_t)r->frames.held);
}

static int frame_for(struct run *r, uint32_t s)
{
	uint64_t iova;

	if (r->fb_va[s])
		return 0;
	r->fb_va[s] = vcu_fake_alloc((size_t)r->info.fb_sz[0] + r->info.fb_sz[1], &iova);
	if (!r->fb_va[s])
		return -1;
	r->fb[s].index = s;
	r->fb[s].dma[0] = iova;
	r->fb[s].dma[1] = iova + r->info.fb_sz[0];
	return 0;
}

static void load(struct run *r, uint32_t i)
{
	memcpy(r->bs, r->pic[i].au, r->pic[i].len);
	r->b.bytes = r->pic[i].len;
}

static int header(struct run *r)
{
	struct vdec_rect crop;
	uint32_t changed, dpb;
	int e;

	load(r, 0);
	e = vdec_inst_decode(&r->in, &r->b, 0, &changed, r->timeout_ms);
	if (e || !(changed & VDEC_RES_CHANGE)) {
		rt_logf("RESULT decode failed: the sequence header gave %d, changes 0x%x, %u codec checks refused", e,
			changed, r->in.codec_refused);
		return -1;
	}
	vdec_inst_pic(&r->in, &r->info, &crop, &dpb);
	if (!r->info.fb_sz[0] || r->info.fb_sz[0] > (64u << 20) || r->info.fb_sz[1] > (64u << 20)) {
		rt_logf("RESULT decode failed: frame buffer sizes %u and %u", r->info.fb_sz[0], r->info.fb_sz[1]);
		return -1;
	}
	rt_logf("RESULT decode header: %ux%u, buffers %ux%u (%u and %u bytes), visible %ux%u at %d,%d, DPB %u",
		r->info.pic_w, r->info.pic_h, r->info.buf_w, r->info.buf_h, r->info.fb_sz[0], r->info.fb_sz[1],
		crop.width, crop.height, crop.left, crop.top, dpb);
	return 0;
}

int vdec_drive(const char *plan, uint32_t codec, int64_t timeout_ms)
{
	static struct run R;
	static struct vdec_core D;
	struct run *r = &R;
	struct vcu_run_msg run;
	uint32_t max_len, i, changed, shown, matched = 0;
	uint64_t iova;
	int e;

	r->timeout_ms = timeout_ms;
	if (plan) {
		r->pic = read_plan(plan, &r->pics, &max_len);
		if (!r->pic)
			return 1;
	}
	if (vcu_fake_wait_run(timeout_ms, &run)) {
		rt_logf("RESULT the daemon did not say hello (IPI_VCU_INIT) in %lld ms", (long long)timeout_ms);
		return 1;
	}
	vdec_core_init(&D, vcu_fake_core(), &ops, 0);
	mtk_vdec_frames_init(&r->frames);
	e = vdec_inst_open(&D, &r->in, codec, 2, timeout_ms);
	if (e) {
		rt_logf("RESULT decode failed: AP_IPIMSG_DEC_INIT gave %d (daemon status %d)", e, r->in.failure);
		return 1;
	}
	if (!plan) {
		e = vdec_inst_close(&r->in, timeout_ms);
		rt_logf("RESULT codec %u INIT acknowledged, DEINIT %d, locks %u, IRQ waits %u",
			codec, e, locks, D.irq_waits);
		return e || locks || D.irq_waits;
	}
	r->b.capacity = (max_len + 0xFFFFu) & ~0xFFFFu;
	r->bs = vcu_fake_alloc(r->b.capacity, &iova);
	if (!r->bs)
		return 1;
	r->b.index = 0;
	r->b.dma = iova;
	if (r->pics && header(r))
		return 1;

	for (i = 0; i < r->pics && !r->errors; i++) {
		uint32_t s = r->pic[i].surface;
		int f = mtk_vdec_frames_target(&r->frames, s), exact = codec != VDEC_H265;
		uint64_t held, next, mine;

		/* A surface the decoder holds: for H.264 and VP9, or a picture's
		 * own reference, the plan is wrong; for HEVC a spare takes it. */
		if (f != (int)s && (exact || ((r->pic[i].refs >> s) & 1)))
			fail(r, "the surface is still held by the decoder", i, s, (uint32_t)r->frames.held);
		else if (f < 0)
			fail(r, "no spare frame buffer for a surface the decoder holds", i, s, (uint32_t)r->frames.held);
		if (r->errors)
			break;
		if (frame_for(r, (uint32_t)f))
			return 1;
		r->cur = (uint32_t)f;
		r->spares += f != (int)s;
		load(r, i);
		e = vdec_inst_decode(&r->in, &r->b, &r->fb[f], &changed, timeout_ms);
		if (e || (changed & (VDEC_HW_NOT_SUPPORT | VDEC_NEED_SEQ_HEADER | VDEC_RES_CHANGE))) {
			fail(r, "AP_IPIMSG_DEC_START failed", i, (uint32_t)e, changed);
			break;
		}
		mtk_vdec_frames_sent(&r->frames, s, (uint32_t)f);
		shown = r->shown;
		collect(r, i, 0);
		copy_spares(r, i);
		/* No reordering: the picture is out when its decode is done. */
		if (codec == VDEC_VP9 && !vp9_shown(r->pic[i].au, r->pic[i].len)) {
			if (r->shown != shown)
				fail(r, "a hidden frame on the display list", i, r->shown - shown, s);
			check_frame(r, i, r->cur, 0);
		} else if (r->shown != shown + 1) {
			fail(r, "the picture was not on the display list after its decode", i, r->shown - shown, s);
		}
		if (i + 1 < r->pics) {
			held = r->frames.held;
			next = mtk_vdec_frames_of(&r->frames, r->pic[i + 1].refs);
			mine = mtk_vdec_frames_of(&r->frames, r->pic[i].refs) | 1ull << f;
			if (exact ? held != next : (next & ~held) || (held & ~mine))
				fail(r, "the decoder holds other frames than the next picture\x27s references", i,
				     (uint32_t)held, r->pic[i + 1].refs);
			else
				matched++;
		}
	}
	if (!r->errors) {
		e = vdec_inst_reset(&r->in, VDEC_FLUSH, timeout_ms);
		if (e)
			fail(r, "AP_IPIMSG_DEC_RESET failed", i, (uint32_t)e, 0);
		collect(r, i, 1);
		if (r->frames.held)
			fail(r, "frames not given back after the flush", i, (uint32_t)r->frames.held,
			     (uint32_t)(r->frames.held >> 32));
	}
	e = vdec_inst_close(&r->in, timeout_ms);
	if (e && !r->errors)
		fail(r, "AP_IPIMSG_DEC_DEINIT failed", i, (uint32_t)e, 0);
	if (locks != unlocks || r->in.codec_refused || r->in.bad || D.orphans)
		fail(r, "requests from the daemon", i, locks - unlocks, r->in.codec_refused + r->in.bad + D.orphans);
	if (r->errors)
		return 1;
	rt_logf("RESULT decode: %u pictures, %u frames shown, %u made-up frames checked, held frames matched the "
		"references %u times, %u frames back on the free list",
		r->pics, r->shown, r->fakes, matched, r->freed);
	rt_logf("RESULT decode requests: %u core locks, %u interrupt waits, %u frame callbacks", locks, D.irq_waits,
		r->in.puts);
	rt_logf("RESULT decode spares: %u pictures into a spare frame buffer, %u copied into their surfaces",
		r->spares, r->copies);
	return 0;
}
