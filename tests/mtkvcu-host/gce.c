// SPDX-License-Identifier: GPL-2.0
/* Exact packet encodings and a model of the owned GCE thread registers. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "gce_hw.h"
#include "vdec_mmio.h"

static const uint64_t packet = 0x22008000ull;
static const uint64_t scratch = 0x120004000ull;

static int owns(void *context, uint64_t addr, uint32_t bytes)
{
	(void)context;
	return addr >= scratch && addr - scratch <= 4096u - bytes;
}

static uint64_t instruction(uint32_t upper, uint32_t lower)
{
	return (uint64_t)upper << 32 | lower;
}

static void packets(void)
{
	const struct mtkvcu_gce_op decode[] = {
		{.opcode = CMD_WRITE, .addr = 0x16020004, .data = 0x11223344, .mask = 0xff},
		{.opcode = CMD_POLL_REG, .addr = 0x16020008, .data = 3, .mask = 7},
		{.opcode = CMD_WAIT_EVENT, .data = 1},
		{.opcode = CMD_MEM_MV, .addr = 0x160250a4, .data = scratch},
		{.opcode = CMD_READ, .addr = 0x16000000},
		{.opcode = CMD_POLL_ADDR, .addr = scratch, .data = 4, .mask = 0xff},
	};
	struct mtkvcu_gce_submit req = {.handle = 5, .codec = VCU_VDEC, .count = sizeof(decode) / sizeof(*decode)};
	uint64_t words[64];
	unsigned n;

	assert(vcu_gce_thread(VCU_VDEC, 0) == 7);
	assert(vcu_gce_thread(VCU_VENC, 0) == 12 && vcu_gce_thread(VCU_VENC, 1) == 23);
	assert(vcu_gce_thread(VCU_VDEC, 1) == VCU_GCE_INVALID);
	assert(vcu_gce_thread(VCU_VENC, 2) == VCU_GCE_INVALID);
	assert(vcu_gce_compile(&req, decode, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK);
	assert(n == 23);
	assert(words[0] == instruction(0xa0800000, 0x1602));
	assert(words[1] == instruction(0x02000000, 0xffffff00));
	assert(words[2] == instruction(0x91000006, 0x11223344));
	assert(words[3] == instruction(0x02000000, 0xfffffff8));
	assert(words[4] == instruction(0x028a0000, 0x16020008));
	assert(words[5] == instruction(0x088a0001, 3));
	assert(words[6] == instruction(0x20000001, 0x80008001));
	assert(words[7] == instruction(0xa0800000, 0x1602));
	assert(words[8] == instruction(0x80800001, 0x50a60000));
	assert(words[9] == instruction(0xa0800000, 0x12000));
	assert(words[10] == instruction(0x90404002, 0x10000));
	assert(words[11] == instruction(0xa0800000, 0x1600));
	assert(words[12] == instruction(0x80800001, 0x20000));
	assert(words[13] == instruction(0xa0800001, 4));
	assert(words[14] == instruction(0xa0800003, 0xff));
	assert(words[15] == instruction(0xa0800000, 0x12000));
	assert(words[16] == instruction(0x80800002, 0x40020000));
	assert(words[17] == instruction(0xa0eb0002, 0x20003));
	assert(words[18] == instruction(0xa0800000, (uint32_t)((packet + 21 * 8) >> 3)));
	assert(words[19] == instruction(0xb0e00000, 0x20001));
	assert(words[20] == instruction(0x10000001, (uint32_t)((packet + 15 * 8) >> 3)));
	assert(words[21] == instruction(0x40000000, 1));
	assert(words[22] == instruction(0x10000000, 1));

	struct mtkvcu_gce_op op = {.opcode = CMD_WAIT_EVENT, .data = 32};
	req.count = 1;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	req.codec = VCU_VENC;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK);
	assert(words[0] == instruction(0x20000081, 0x80008001));
	op.data = 39;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK);
	assert(words[0] == instruction(0x20000089, 0x80008001));
	op.data = 40;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK);
	assert(words[0] == instruction(0x20000088, 0x80008001));
	op.data = 6;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op.data = 36;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);

	op = (struct mtkvcu_gce_op){.opcode = CMD_WRITE, .addr = 0x10001084, .mask = 0xffffffff};
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op.addr = 0x17020000;
	op.data = (1ull << 32) | 0x1234;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK);
	assert(words[1] == instruction(0x90000002, 0x1234));
	op.data = 0;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 3, &n) == VCU_GCE_NOSPACE && !n);
	op.opcode = CMD_SEC_WRITE;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op = (struct mtkvcu_gce_op){.opcode = CMD_MEM_MV, .addr = 0x17020000, .data = scratch + 4096};
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op.data = scratch + 4093;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op.data = scratch;
	assert(vcu_gce_compile(&req, &op, NULL, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	req.count = 0;
	assert(vcu_gce_compile(&req, NULL, owns, NULL, packet, words, 64, &n) == VCU_GCE_OK && n == 2);

	/* The decoder's registers are the ones the CPU has: every page of
	 * vdec_mmio.h, neither larb4 nor the gaps, and on the SYS page only the
	 * library's two writes. */
	req.codec = VCU_VDEC;
	req.count = 1;
	op = (struct mtkvcu_gce_op){.data = 1, .mask = 0xffffffff};
	for (uint32_t off = 0; off < 0x40000u; off += 8) {
		int page = vcu_vdec_mmio_page(off), sys = off >= 0x2f000 && off < 0x30000;

		op.addr = 0x16000000 + off;
		op.opcode = CMD_READ;
		assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) ==
		       (page >= 0 ? VCU_GCE_OK : VCU_GCE_DENIED));
		op.opcode = CMD_WRITE;
		assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) ==
		       (page >= 0 && (!sys || off == 0x2f000 || off == 0x2f018) ? VCU_GCE_OK : VCU_GCE_DENIED));
	}
	op.addr = 0x1602f018;
	op.data = 0;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
	op.addr = 0x116020000ull;
	assert(vcu_gce_compile(&req, &op, owns, NULL, packet, words, 64, &n) == VCU_GCE_DENIED && !n);
}

#define THREAD_BASE(t) (0x100u + (t) * 0x80u)
#define THREAD_REG(t, r) (THREAD_BASE(t) + (r))

struct model {
	uint32_t reg[1024];
	unsigned thread, tokens, publishes, writes, delays;
	int bits_stuck, reset_stuck;
};

static uint32_t read_reg(void *p, uint32_t off)
{
	struct model *m = p;

	assert(off < 4096 && !(off & 3));
	return m->reg[off / 4];
}

static void write_reg(void *p, uint32_t off, uint32_t value)
{
	struct model *m = p;
	uint32_t base = THREAD_BASE(m->thread), offset = off - base;

	m->writes++;
	if (off == 0x68) {
		assert(value <= 15);
		m->tokens++;
		return;
	}
	assert(off >= base && off < base + 0x80 && !(off & 3));
	if (offset == 0 && !m->reset_stuck)
		value = 0;
	if (offset == 8 && !m->bits_stuck)
		m->reg[(base + 0xc) / 4] = value ? 2 : 0;
	if (offset == 0x10) {
		m->reg[off / 4] &= value;
		return;
	}
	if (offset == 4 && value)
		assert(m->publishes && m->reg[(base + 0x20) / 4] == (packet >> 3));
	m->reg[off / 4] = value;
}

static void delay(void *p, unsigned usec)
{
	struct model *m = p;

	assert(usec == 1);
	m->delays++;
}

static void publish(void *p)
{
	((struct model *)p)->publishes++;
}

static void hardware(void)
{
	struct model m = {.thread = 7};
	const struct vcu_gce_io io = {&m, read_reg, write_reg, delay, publish};
	struct vcu_gce_hw hw = {.io = &io};

	m.reg[THREAD_REG(7, 4) / 4] = 1;
	assert(vcu_gce_channels_idle(&io, VCU_VDEC) == VCU_GCE_BUSY);
	assert(vcu_gce_start(&hw, 7, packet, 8) == VCU_GCE_BUSY && !m.writes && !hw.armed);
	m.reg[THREAD_REG(7, 4) / 4] = 0;
	assert(vcu_gce_channels_idle(&io, VCU_VDEC) == VCU_GCE_OK);
	vcu_gce_clear_events(&io, VCU_VDEC);
	assert(m.tokens == 13);
	assert(vcu_gce_start(&hw, 7, packet, 8) == VCU_GCE_OK);
	assert(hw.armed && hw.start == packet >> 3 && hw.end == hw.start + 8);
	assert(vcu_gce_poll(&hw) == 1);
	m.reg[THREAD_REG(7, 0x20) / 4] = hw.end - 1;
	m.reg[THREAD_REG(7, 0x28) / 4] = 1;
	assert(vcu_gce_poll(&hw) == VCU_GCE_OK);
	assert(vcu_gce_stop(&hw) == VCU_GCE_OK && !hw.armed);
	assert(m.reg[THREAD_REG(7, 4) / 4] == 0);

	assert(vcu_gce_start(&hw, 7, packet, 8) == VCU_GCE_OK);
	m.reg[THREAD_REG(7, 0x10) / 4] = 2;
	assert(vcu_gce_poll(&hw) == VCU_GCE_IO);
	m.bits_stuck = 1;
	assert(vcu_gce_stop(&hw) == VCU_GCE_TIMEOUT && hw.armed);
	m.bits_stuck = 0;
	m.reset_stuck = 1;
	assert(vcu_gce_stop(&hw) == VCU_GCE_TIMEOUT && hw.armed);
	m.reset_stuck = 0;
	assert(vcu_gce_stop(&hw) == VCU_GCE_OK && !hw.armed);
	assert(m.reg[THREAD_REG(7, 0x10) / 4] == 0);

	m.reg[THREAD_REG(23, 4) / 4] = 1;
	assert(vcu_gce_channels_idle(&io, VCU_VENC) == VCU_GCE_BUSY);
	m.reg[THREAD_REG(23, 4) / 4] = 0xffffffffu;
	assert(vcu_gce_channels_idle(&io, VCU_VENC) == VCU_GCE_IO);
}

int main(void)
{
	packets();
	hardware();
	puts("GCE codec packets: exact encodings, address isolation, EOC and abort quarantine passed");
	return 0;
}
