// SPDX-License-Identifier: GPL-2.0
#include "codec_irq_core.h"

/* VDEC primary IRQ on the MT6789, as in stock mtk-vcodec-common. */
#define VDEC_ACTIVE_REG 0x0u
#define VDEC_MCORE_REG 0x60u
#define VDEC_STATUS_REG 0xa4u
#define VDEC_CRC_REG 0x19cu
#define VDEC_HW_ACTIVE 0x10u
#define VDEC_DONE 0x10000u
#define VDEC_CRC_PENDING 0x10u
#define VDEC_MCORE 1u
#define VDEC_IRQ_CONFIG 0x11u
#define VDEC_IRQ_CLEAR 0x10u

/* Core 0 uses VENC_SYS. These are the individual stock W1C writes. */
#define VENC_STATUS_REG 0x5cu
#define VENC_ACK_REG 0x60u
#define VENC_KNOWN_STATUS 0xbfu

static int vdec_ack(const struct codec_irq_io *io, uint32_t *status)
{
	uint32_t v = io->read(io->ctx, CODEC_IRQ_DEC_BASE, VDEC_ACTIVE_REG);
	uint32_t done;

	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	if (v & VDEC_HW_ACTIVE)
		return CODEC_IRQ_BUSY;
	done = io->read(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_STATUS_REG);
	if (done == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	if (!(done & VDEC_DONE))
		return CODEC_IRQ_NONE;
	v = io->read(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_CRC_REG);
	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	if (v & VDEC_CRC_PENDING)
		return CODEC_IRQ_BUSY;
	v = io->read(io->ctx, CODEC_IRQ_DEC_BASE, VDEC_MCORE_REG);
	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	/* VDEC_SOC_GCON is absent from this board's decoder resources. */
	if (v & VDEC_MCORE)
		return CODEC_IRQ_UNSUPPORTED;
	v = io->read(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_STATUS_REG);
	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	if (!(v & VDEC_DONE))
		return CODEC_IRQ_NONE;
	io->write(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_STATUS_REG, v | VDEC_IRQ_CONFIG);
	v = io->read(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_STATUS_REG);
	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	io->write(io->ctx, CODEC_IRQ_DEC_MISC, VDEC_STATUS_REG, v & ~VDEC_IRQ_CLEAR);
	*status = done;
	return CODEC_IRQ_COMPLETE;
}

static int venc_ack(const struct codec_irq_io *io, uint32_t *status)
{
	static const uint32_t masks[] = { 0x10, 0x20, 0x08, 0x01, 0x02, 0x04, 0x80 };
	uint32_t v = io->read(io->ctx, CODEC_IRQ_ENC_CORE, VENC_STATUS_REG);

	if (v == 0xffffffffu)
		return CODEC_IRQ_FAULT;
	if (!v)
		return CODEC_IRQ_NONE;
	if (!(v & VENC_KNOWN_STATUS))
		return CODEC_IRQ_UNSUPPORTED;
	for (unsigned i = 0; i < sizeof(masks) / sizeof(*masks); i++)
		if (v & masks[i])
			io->write(io->ctx, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, masks[i]);
	*status = v & VENC_KNOWN_STATUS;
	return CODEC_IRQ_COMPLETE;
}

int codec_irq_ack(const struct codec_irq_io *io, enum codec_engine engine, int powered, uint32_t *status)
{
	*status = 0;
	if (!powered)
		return CODEC_IRQ_OFFLINE;
	if (engine == CODEC_VDEC)
		return vdec_ack(io, status);
	if (engine == CODEC_VENC)
		return venc_ack(io, status);
	return CODEC_IRQ_UNSUPPORTED;
}

int codec_irq_arm(struct codec_irq_queue *q, uint32_t owner)
{
	if (!owner || q->owner)
		return CODEC_IRQ_BUSY;
	if (q->fault)
		return q->fault;
	if (++q->epoch == 0)
		++q->epoch;
	q->owner = owner;
	q->head = q->count = 0;
	return 0;
}

void codec_irq_disarm(struct codec_irq_queue *q)
{
	q->owner = 0;
	q->head = q->count = 0;
}

int codec_irq_push(struct codec_irq_queue *q, uint32_t status)
{
	if (!q->owner)
		return CODEC_IRQ_OFFLINE;
	if (q->fault)
		return q->fault;
	if (q->count == CODEC_IRQ_QUEUE_DEPTH)
		return q->fault = CODEC_IRQ_FAULT;
	q->pending[(q->head + q->count) % CODEC_IRQ_QUEUE_DEPTH] = status;
	q->count++;
	return CODEC_IRQ_COMPLETE;
}

int codec_irq_take(struct codec_irq_queue *q, uint32_t owner, uint64_t epoch, uint32_t *status)
{
	if (!owner || owner != q->owner || epoch != q->epoch)
		return CODEC_IRQ_OFFLINE;
	if (q->fault)
		return q->fault;
	if (!q->count)
		return CODEC_IRQ_NONE;
	*status = q->pending[q->head];
	q->head = (q->head + 1) % CODEC_IRQ_QUEUE_DEPTH;
	q->count--;
	return CODEC_IRQ_COMPLETE;
}
