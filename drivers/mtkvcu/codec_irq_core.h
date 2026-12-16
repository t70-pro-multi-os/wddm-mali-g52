/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_CODEC_IRQ_CORE_H
#define MTK_CODEC_IRQ_CORE_H

#include "codec_power.h"

enum codec_irq_page { CODEC_IRQ_DEC_BASE, CODEC_IRQ_DEC_MISC, CODEC_IRQ_ENC_CORE, CODEC_IRQ_PAGES };

enum codec_irq_result {
	CODEC_IRQ_NONE = 0,
	CODEC_IRQ_COMPLETE = 1,
	CODEC_IRQ_BUSY = 2,
	CODEC_IRQ_FAULT = -1,
	CODEC_IRQ_UNSUPPORTED = -2,
	CODEC_IRQ_OFFLINE = -3,
	CODEC_IRQ_TIMEOUT = -4
};

struct codec_irq_io {
	void *ctx;
	uint32_t (*read)(void *, enum codec_irq_page, uint32_t);
	void (*write)(void *, enum codec_irq_page, uint32_t, uint32_t);
};

/* Call with the selected engine powered and with exclusive status
 * register access. A powered-off call performs no register accesses. */
int codec_irq_ack(const struct codec_irq_io *io, enum codec_engine engine, int powered, uint32_t *status);

#define CODEC_IRQ_QUEUE_DEPTH 32u
struct codec_irq_queue {
	uint64_t epoch;
	uint32_t owner;
	uint32_t pending[CODEC_IRQ_QUEUE_DEPTH];
	unsigned head, count;
	int fault;
};

/* The caller serializes queue access. The epoch identifies an acquisition
 * even if the same codec instance locks the hardware again. */
int codec_irq_arm(struct codec_irq_queue *q, uint32_t owner);
void codec_irq_disarm(struct codec_irq_queue *q);
int codec_irq_push(struct codec_irq_queue *q, uint32_t status);
int codec_irq_take(struct codec_irq_queue *q, uint32_t owner, uint64_t epoch, uint32_t *status);

#endif
