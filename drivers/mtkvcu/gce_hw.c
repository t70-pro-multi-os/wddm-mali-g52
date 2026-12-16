// SPDX-License-Identifier: GPL-2.0
#include "gce_hw.h"

/* Nonsecure MT6789 GCE v4 thread registers. The global IRQ and reset
 * registers belong to all clients and are outside this interface. */
enum {
	THR_BASE = 0x100, THR_STRIDE = 0x80,
	THR_RESET = 0, THR_ENABLE = 4, THR_SUSPEND = 8, THR_STATUS = 0xc,
	THR_IRQ_STATUS = 0x10, THR_IRQ_ENABLE = 0x14,
	THR_PC = 0x20, THR_END = 0x24, THR_COOKIE = 0x28,
	THR_PRIORITY = 0x40, THR_CYCLES = 0x50, SYNC_TOKEN_UPDATE = 0x68
};
enum { THREAD_ON = 1, THREAD_SUSPENDED = 2, IRQ_DONE = 1, IRQ_ERROR = 0x12 };

#define THR_OFFSET(h, off) (THR_BASE + (h)->thread * THR_STRIDE + (off))
#define RD(h, off) ((h)->io->read((h)->io->context, THR_OFFSET(h, off)))
#define WR(h, off, v) ((h)->io->write((h)->io->context, THR_OFFSET(h, off), v))

static int reset(struct vcu_gce_hw *h)
{
	WR(h, THR_RESET, 1);
	for (unsigned i = 0; i < 20; i++) {
		uint32_t live = RD(h, THR_RESET);

		if (live == 0xffffffffu)
			return VCU_GCE_IO;
		if (!(live & 1u))
			return VCU_GCE_OK;
		h->io->delay(h->io->context, 1);
	}
	return VCU_GCE_TIMEOUT;
}

static int clear_status(struct vcu_gce_hw *h)
{
	uint32_t status = RD(h, THR_IRQ_STATUS);

	if (status == 0xffffffffu)
		return VCU_GCE_IO;
	if (status)
		WR(h, THR_IRQ_STATUS, ~status);
	return VCU_GCE_OK;
}

int vcu_gce_channels_idle(const struct vcu_gce_io *io, uint32_t codec)
{
	int first = vcu_gce_thread(codec, 0), second = vcu_gce_thread(codec, 1);
	uint32_t status;

	if (first < 0)
		return VCU_GCE_INVALID;
	status = io->read(io->context, THR_BASE + (unsigned)first * THR_STRIDE + THR_ENABLE);
	if (status == 0xffffffffu)
		return VCU_GCE_IO;
	if (status & THREAD_ON)
		return VCU_GCE_BUSY;
	if (second >= 0) {
		status = io->read(io->context, THR_BASE + (unsigned)second * THR_STRIDE + THR_ENABLE);
		if (status == 0xffffffffu)
			return VCU_GCE_IO;
		if (status & THREAD_ON)
			return VCU_GCE_BUSY;
	}
	return VCU_GCE_OK;
}

int vcu_gce_start(struct vcu_gce_hw *h, unsigned thread, uint64_t packet, unsigned words)
{
	uint32_t live;
	int r;

	if (h->armed)
		return VCU_GCE_BUSY;
	if ((thread != 7 && thread != 12 && thread != 23) || !packet ||
	    (packet & (VCU_GCE_WORD_BYTES - 1u)) || words < 2 || words > VCU_GCE_MAX_WORDS ||
	    packet >= VCU_GCE_BUS_LIMIT - (uint64_t)words * VCU_GCE_WORD_BYTES)
		return VCU_GCE_INVALID;

	h->thread = thread;
	live = RD(h, THR_ENABLE);
	if (live == 0xffffffffu)
		return VCU_GCE_IO;
	if (live & THREAD_ON)
		return VCU_GCE_BUSY;
	r = reset(h);
	if (r)
		return r;
	r = clear_status(h);
	if (r)
		return r;

	h->start = (uint32_t)(packet >> VCU_GCE_PC_SHIFT);
	h->end = h->start + words;
	h->cookie = RD(h, THR_COOKIE);
	if (h->cookie == 0xffffffffu)
		return VCU_GCE_IO;
	WR(h, THR_SUSPEND, 0);
	WR(h, THR_CYCLES, 0);
	WR(h, THR_PRIORITY, 1);
	WR(h, THR_END, h->end);
	WR(h, THR_PC, h->start);
	/* The software deadline and cookie track EOC with the line masked. */
	WR(h, THR_IRQ_ENABLE, 0);
	if (RD(h, THR_END) != h->end || RD(h, THR_PC) != h->start)
		return VCU_GCE_IO;
	h->io->publish(h->io->context);
	h->armed = 1;
	WR(h, THR_ENABLE, THREAD_ON);
	live = RD(h, THR_ENABLE);
	return live == 0xffffffffu ? VCU_GCE_IO : VCU_GCE_OK;
}

/* Zero is verified EOC, one is pending, and an error requires stopping
 * the channel before exposing or releasing the command and data pages. */
int vcu_gce_poll(struct vcu_gce_hw *h)
{
	uint32_t status, pc, cookie;

	if (!h->armed)
		return VCU_GCE_INVALID;
	status = RD(h, THR_IRQ_STATUS);
	pc = RD(h, THR_PC);
	cookie = RD(h, THR_COOKIE);
	if (status == 0xffffffffu || pc == 0xffffffffu || cookie == 0xffffffffu || (status & IRQ_ERROR))
		return VCU_GCE_IO;
	if (pc < h->start || pc > h->end)
		return VCU_GCE_IO;
	if (pc >= h->end - 1u && ((status & IRQ_DONE) || cookie != h->cookie))
		return VCU_GCE_OK;
	return 1;
}

int vcu_gce_stop(struct vcu_gce_hw *h)
{
	uint32_t live;
	int r;

	if (!h->armed)
		return VCU_GCE_OK;
	live = RD(h, THR_ENABLE);
	if (live == 0xffffffffu)
		return VCU_GCE_IO;
	if (live & THREAD_ON) {
		unsigned i;

		WR(h, THR_SUSPEND, 1);
		for (i = 0; i < 100; i++) {
			uint32_t state = RD(h, THR_STATUS);
			uint32_t enabled = RD(h, THR_ENABLE);

			if (state == 0xffffffffu || enabled == 0xffffffffu)
				return VCU_GCE_IO;
			if ((state & THREAD_SUSPENDED) || !(enabled & THREAD_ON))
				break;
			h->io->delay(h->io->context, 1);
		}
		if (i == 100)
			return VCU_GCE_TIMEOUT;
	}
	r = reset(h);
	if (r)
		return r;
	WR(h, THR_ENABLE, 0);
	WR(h, THR_IRQ_ENABLE, 0);
	WR(h, THR_SUSPEND, 0);
	r = clear_status(h);
	if (r || RD(h, THR_ENABLE) != 0)
		return VCU_GCE_IO;
	h->armed = 0;
	return VCU_GCE_OK;
}

void vcu_gce_clear_events(const struct vcu_gce_io *io, uint32_t codec)
{
	static const uint16_t vdec[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 15};
	static const uint16_t venc[] = {0x81, 0x82, 0x84, 0x89, 0x88, 0x85};
	const uint16_t *events = codec == VCU_VDEC ? vdec : venc;
	unsigned count = codec == VCU_VDEC ? sizeof(vdec) / sizeof(*vdec) : sizeof(venc) / sizeof(*venc);

	for (unsigned i = 0; i < count; i++)
		io->write(io->context, SYNC_TOKEN_UPDATE, events[i]);
}
