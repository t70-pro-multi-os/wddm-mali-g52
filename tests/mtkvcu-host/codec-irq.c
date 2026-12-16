// SPDX-License-Identifier: GPL-2.0
/* Software-only register model for codec IRQ acknowledgement and queuing. */
#include <stdio.h>
#include <string.h>

#include "codec_irq_core.h"

#define DEC_ACTIVE_REG 0x00u
#define DEC_MCORE_REG 0x60u
#define DEC_STATUS_REG 0xa4u
#define DEC_CRC_REG 0x19cu
#define VENC_STATUS_REG 0x5cu
#define VENC_ACK_REG 0x60u
#define VDEC_DONE (1u << 16)
#define VDEC_ACTIVE (1u << 4)
#define VDEC_CRC_PENDING (1u << 4)
#define VDEC_MCORE 1u
#define VENC_KNOWN 0xbfu
#define TRACE_MAX 64u
#define REG_WORDS 128u

static unsigned checks;
static unsigned failures;

#define CHECK(expr)                                                               \
	do {                                                                       \
		checks++;                                                            \
		if (!(expr)) {                                                       \
			fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #expr); \
			failures++;                                                  \
		}                                                                  \
	} while (0)

enum trace_op { TRACE_READ, TRACE_WRITE };

struct access {
	enum trace_op op;
	enum codec_irq_page page;
	uint32_t offset;
	uint32_t value;
};

struct model {
	uint32_t regs[CODEC_IRQ_PAGES][REG_WORDS];
	struct access trace[TRACE_MAX];
	unsigned ntrace;
	enum codec_irq_page override_page;
	uint32_t override_offset, override_value;
	unsigned override_nth, override_seen;
	int override_enabled;
};

static void record(struct model *m, enum trace_op op, enum codec_irq_page page,
		   uint32_t offset, uint32_t value)
{
	if (m->ntrace == TRACE_MAX) {
		CHECK(0 && "trace capacity exceeded");
		return;
	}
	m->trace[m->ntrace++] = (struct access){op, page, offset, value};
}

static int valid_register(enum codec_irq_page page, uint32_t offset)
{
	return page >= 0 && page < CODEC_IRQ_PAGES && !(offset & 3u) &&
	       offset / 4u < REG_WORDS;
}

static uint32_t model_read(void *ctx, enum codec_irq_page page, uint32_t offset)
{
	struct model *m = ctx;
	uint32_t value;

	if (!valid_register(page, offset)) {
		CHECK(0 && "invalid read");
		return 0xffffffffu;
	}
	value = m->regs[page][offset / 4u];
	if (m->override_enabled && page == m->override_page &&
	    offset == m->override_offset && ++m->override_seen == m->override_nth)
		value = m->override_value;
	record(m, TRACE_READ, page, offset, value);
	return value;
}

static void model_write(void *ctx, enum codec_irq_page page, uint32_t offset,
			uint32_t value)
{
	struct model *m = ctx;

	if (!valid_register(page, offset)) {
		CHECK(0 && "invalid write");
		return;
	}
	record(m, TRACE_WRITE, page, offset, value);
	m->regs[page][offset / 4u] = value;
}

static void reset_model(struct model *m)
{
	memset(m, 0, sizeof(*m));
}

static void check_trace(const struct model *m, const struct access *expected,
			unsigned count)
{
	CHECK(m->ntrace == count);
	for (unsigned i = 0; i < count && i < m->ntrace; i++) {
		CHECK(m->trace[i].op == expected[i].op);
		CHECK(m->trace[i].page == expected[i].page);
		CHECK(m->trace[i].offset == expected[i].offset);
		CHECK(m->trace[i].value == expected[i].value);
	}
}

static unsigned write_count(const struct model *m)
{
	unsigned n = 0;

	for (unsigned i = 0; i < m->ntrace; i++)
		n += m->trace[i].op == TRACE_WRITE;
	return n;
}

static struct codec_irq_io model_io(struct model *m)
{
	return (struct codec_irq_io){.ctx = m, .read = model_read, .write = model_write};
}

static void test_power_gate(void)
{
	struct model m;
	struct codec_irq_io io;
	uint32_t status;

	reset_model(&m);
	io = model_io(&m);
	for (enum codec_engine engine = CODEC_VDEC; engine <= CODEC_VENC; engine++) {
		status = 0xdeadbeefu;
		CHECK(codec_irq_ack(&io, engine, 0, &status) == CODEC_IRQ_OFFLINE);
		CHECK(status == 0);
		CHECK(m.ntrace == 0);
	}
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_ENGINES, 1, &status) == CODEC_IRQ_UNSUPPORTED);
	CHECK(status == 0);
	CHECK(m.ntrace == 0);
}

static void test_vdec_busy_and_multicore(void)
{
	struct model m;
	struct codec_irq_io io;
	uint32_t status;

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_BASE][DEC_ACTIVE_REG / 4] = VDEC_ACTIVE;
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_BUSY);
	CHECK(status == 0);
	CHECK(m.ntrace == 1 && write_count(&m) == 0);
	CHECK(m.trace[0].op == TRACE_READ);
	CHECK(m.trace[0].page == CODEC_IRQ_DEC_BASE);
	CHECK(m.trace[0].offset == DEC_ACTIVE_REG);
	CHECK(m.trace[0].value == VDEC_ACTIVE);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	m.regs[CODEC_IRQ_DEC_MISC][DEC_CRC_REG / 4] = VDEC_CRC_PENDING;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_BUSY);
	CHECK(status == 0);
	CHECK(m.ntrace == 3 && write_count(&m) == 0);
	CHECK(m.trace[2].page == CODEC_IRQ_DEC_MISC);
	CHECK(m.trace[2].offset == DEC_CRC_REG);
	CHECK(m.trace[2].value == VDEC_CRC_PENDING);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	m.regs[CODEC_IRQ_DEC_BASE][DEC_MCORE_REG / 4] = VDEC_MCORE;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_UNSUPPORTED);
	CHECK(status == 0);
	CHECK(m.ntrace == 4 && write_count(&m) == 0);
	CHECK(m.trace[3].page == CODEC_IRQ_DEC_BASE);
	CHECK(m.trace[3].offset == DEC_MCORE_REG);
	CHECK(m.trace[3].value == VDEC_MCORE);
}

static void test_vdec_all_ones_denial(void)
{
	struct model m;
	struct codec_irq_io io;
	uint32_t status;

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_BASE][DEC_ACTIVE_REG / 4] = 0xffffffffu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 1 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = 0xffffffffu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 2 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	m.regs[CODEC_IRQ_DEC_MISC][DEC_CRC_REG / 4] = 0xffffffffu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 3 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	m.regs[CODEC_IRQ_DEC_BASE][DEC_MCORE_REG / 4] = 0xffffffffu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 4 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	m.override_enabled = 1;
	m.override_page = CODEC_IRQ_DEC_MISC;
	m.override_offset = DEC_STATUS_REG;
	m.override_nth = 2;
	m.override_value = 0xffffffffu;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 5 && write_count(&m) == 0);
	CHECK(m.trace[4].value == 0xffffffffu);
}

static void test_vdec_completion(void)
{
	struct model m;
	struct codec_irq_io io;
	uint32_t status = 0xdeadbeefu;
	static const struct access expected[] = {
		{TRACE_READ, CODEC_IRQ_DEC_BASE, DEC_ACTIVE_REG, 0},
		{TRACE_READ, CODEC_IRQ_DEC_MISC, DEC_STATUS_REG, VDEC_DONE},
		{TRACE_READ, CODEC_IRQ_DEC_MISC, DEC_CRC_REG, 0},
		{TRACE_READ, CODEC_IRQ_DEC_BASE, DEC_MCORE_REG, 0},
		{TRACE_READ, CODEC_IRQ_DEC_MISC, DEC_STATUS_REG, VDEC_DONE},
		{TRACE_WRITE, CODEC_IRQ_DEC_MISC, DEC_STATUS_REG, VDEC_DONE | 0x11u},
		{TRACE_READ, CODEC_IRQ_DEC_MISC, DEC_STATUS_REG, VDEC_DONE | 0x11u},
		{TRACE_WRITE, CODEC_IRQ_DEC_MISC, DEC_STATUS_REG, (VDEC_DONE | 0x11u) & ~0x10u},
	};

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_DEC_MISC][DEC_STATUS_REG / 4] = VDEC_DONE;
	CHECK(codec_irq_ack(&io, CODEC_VDEC, 1, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == VDEC_DONE);
	check_trace(&m, expected, sizeof(expected) / sizeof(expected[0]));
}

static void test_venc_ack(void)
{
	struct model m;
	struct codec_irq_io io;
	uint32_t status;
	static const struct access expected[] = {
		{TRACE_READ, CODEC_IRQ_ENC_CORE, VENC_STATUS_REG, VENC_KNOWN | 0x400u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x10u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x20u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x08u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x01u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x02u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x04u},
		{TRACE_WRITE, CODEC_IRQ_ENC_CORE, VENC_ACK_REG, 0x80u},
	};

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_ENC_CORE][VENC_STATUS_REG / 4] = VENC_KNOWN | 0x400u;
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_VENC, 1, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == VENC_KNOWN);
	check_trace(&m, expected, sizeof(expected) / sizeof(expected[0]));

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_ENC_CORE][VENC_STATUS_REG / 4] = 0x400u;
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_VENC, 1, &status) == CODEC_IRQ_UNSUPPORTED);
	CHECK(status == 0 && m.ntrace == 1 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	m.regs[CODEC_IRQ_ENC_CORE][VENC_STATUS_REG / 4] = 0xffffffffu;
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_VENC, 1, &status) == CODEC_IRQ_FAULT);
	CHECK(status == 0 && m.ntrace == 1 && write_count(&m) == 0);

	reset_model(&m);
	io = model_io(&m);
	status = 0xdeadbeefu;
	CHECK(codec_irq_ack(&io, CODEC_VENC, 1, &status) == CODEC_IRQ_NONE);
	CHECK(status == 0 && m.ntrace == 1 && write_count(&m) == 0);
}

static void test_queue_fifo_ownership_and_cancel(void)
{
	struct codec_irq_queue q = {0};
	uint32_t status = 0;
	uint64_t epoch;

	CHECK(codec_irq_arm(&q, 0x1234u) == 0);
	epoch = q.epoch;
	CHECK(q.owner == 0x1234u && epoch != 0);
	CHECK(codec_irq_arm(&q, 0x1234u) == CODEC_IRQ_BUSY);
	CHECK(q.epoch == epoch);
	CHECK(codec_irq_push(&q, 0x10000u) == CODEC_IRQ_COMPLETE);
	CHECK(codec_irq_push(&q, 0x20u) == CODEC_IRQ_COMPLETE);
	CHECK(codec_irq_push(&q, 0x04u) == CODEC_IRQ_COMPLETE);
	CHECK(q.count == 3);

	CHECK(codec_irq_take(&q, 0x5678u, epoch, &status) == CODEC_IRQ_OFFLINE);
	CHECK(codec_irq_take(&q, 0x1234u, epoch + 1, &status) == CODEC_IRQ_OFFLINE);
	CHECK(q.count == 3);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == 0x10000u);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == 0x20u);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == 0x04u);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_NONE);

	CHECK(codec_irq_push(&q, 0x77u) == CODEC_IRQ_COMPLETE);
	codec_irq_disarm(&q);
	CHECK(q.owner == 0 && q.count == 0);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_OFFLINE);
	CHECK(codec_irq_arm(&q, 0x1234u) == 0);
	CHECK(q.epoch != epoch);
	CHECK(codec_irq_take(&q, 0x1234u, epoch, &status) == CODEC_IRQ_OFFLINE);
	CHECK(codec_irq_push(&q, 0x88u) == CODEC_IRQ_COMPLETE);
	CHECK(codec_irq_take(&q, 0x1234u, q.epoch, &status) == CODEC_IRQ_COMPLETE);
	CHECK(status == 0x88u);
	codec_irq_disarm(&q);
}

static void test_queue_overflow_quarantine(void)
{
	struct codec_irq_queue q = {0};
	uint32_t status = 0;
	uint64_t epoch;

	CHECK(codec_irq_arm(&q, 0x55u) == 0);
	epoch = q.epoch;
	for (unsigned i = 0; i < CODEC_IRQ_QUEUE_DEPTH; i++)
		CHECK(codec_irq_push(&q, i + 1u) == CODEC_IRQ_COMPLETE);
	CHECK(q.count == CODEC_IRQ_QUEUE_DEPTH);
	CHECK(codec_irq_push(&q, 0xfeedu) == CODEC_IRQ_FAULT);
	CHECK(q.fault == CODEC_IRQ_FAULT);
	CHECK(codec_irq_take(&q, 0x55u, epoch, &status) == CODEC_IRQ_FAULT);
	CHECK(codec_irq_push(&q, 0xbeefu) == CODEC_IRQ_FAULT);
	codec_irq_disarm(&q);
	CHECK(codec_irq_arm(&q, 0x55u) == CODEC_IRQ_FAULT);
	CHECK(q.fault == CODEC_IRQ_FAULT);
}

int main(void)
{
	test_power_gate();
	test_vdec_busy_and_multicore();
	test_vdec_all_ones_denial();
	test_vdec_completion();
	test_venc_ack();
	test_queue_fifo_ownership_and_cancel();
	test_queue_overflow_quarantine();

	printf("codec-irq: %u checks, %u failures\n", checks, failures);
	return failures ? 1 : 0;
}
