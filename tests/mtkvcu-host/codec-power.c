// SPDX-License-Identifier: GPL-2.0
/* Register model for the driver core. Status changes are synthetic. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "codec_power.h"
#include "mmu_core.h"

#define BIT(n) (1u << (n))
#define DISP BIT(21)
#define RESET BIT(0)
#define ISO BIT(1)
#define ON (BIT(2) | BIT(3))
#define CLK_DIS BIT(4)
#define SRAM_PDN BIT(8)
#define SRAM_ACK BIT(12)
#define OFF (ISO | CLK_DIS | SRAM_PDN | SRAM_ACK)
#define DEC_GS BIT(16)
#define ENC_GS BIT(18)
#define DEC_AXI (BIT(24) | BIT(25))
#define ENC_AXI (BIT(26) | BIT(27))
#define DEC_LANE 0x8f00u
#define ENC_LANE 0x008fu
#define INIT_MUX 0xa5008583u
#define VOTE (CODEC_ENC_GATE + 1)
#define ROUTE (VOTE + 1)

struct event {
	int region;
	uint32_t offset, value;
};

struct model {
	uint32_t ctl[2], a, b, spm_clock, protect, protect_ack, mux, shadow, pll, uv;
	uint32_t dec_gate[2], enc_gate;
	uint32_t stuck_clear, missing_on, stuck_off, stuck_sram;
	int reject_vote, fail_route;
	struct mmu_core mmu;
	uint32_t larb[CODEC_ENGINES][MMU_CODEC_PORTS_MAX];
	uint32_t larb_limit;	/* the request limits' registers */
	struct event trace[256];
	unsigned count;
};

static unsigned engine(uint32_t off)
{
	assert(off == 0x340 || off == 0x348);
	return off == 0x348 ? CODEC_VENC : CODEC_VDEC;
}

static void record(struct model *m, int region, uint32_t off, uint32_t value)
{
	assert(m->count < sizeof(m->trace) / sizeof(*m->trace));
	m->trace[m->count++] = (struct event){region, off, value};
}

static void live(const struct model *m, enum codec_engine e)
{
	uint32_t ack = e == CODEC_VDEC ? DEC_GS : ENC_GS;

	assert((m->a & m->b & ack) == ack);
	assert((m->ctl[e] & (ON | RESET | ISO | CLK_DIS)) == (ON | RESET));
}

static int read_register(void *ctx, enum codec_region region, uint32_t off, uint32_t *value)
{
	struct model *m = ctx;

	switch (region) {
	case CODEC_SPM:
		if (off == 0)
			*value = m->spm_clock;
		else if (off == 0x16c)
			*value = m->a;
		else if (off == 0x170)
			*value = m->b;
		else
			*value = m->ctl[engine(off)];
		break;
	case CODEC_INFRA:
		assert(off == 0x2d0 || off == 0x2ec);
		*value = off == 0x2d0 ? m->protect : m->protect_ack;
		break;
	case CODEC_TOP:
		assert(off == 0xf0);
		*value = m->mux;
		break;
	case CODEC_PLL:
		assert(off == 0x340 || off == 0x344 || off == 0x34c);
		*value = off == 0x340 ? BIT(23) | 1 : off == 0x344 ? m->pll : 1;
		break;
	case CODEC_DEC_GATE:
		live(m, CODEC_VDEC);
		assert(off == 0 || off == 8);
		*value = m->dec_gate[off / 8];
		break;
	case CODEC_ENC_GATE:
		live(m, CODEC_VENC);
		assert(off == 0);
		*value = m->enc_gate;
		break;
	}
	return 0;
}

static void write_island(struct model *m, unsigned e, uint32_t value)
{
	uint32_t ack = e == CODEC_VDEC ? DEC_GS : ENC_GS;
	uint32_t axi = e == CODEC_VDEC ? DEC_AXI : ENC_AXI;

	assert(m->spm_clock & 1);
	assert(m->uv >= (e == CODEC_VDEC ? 550000u : 600000u));
	if ((value & ON) == ON) {
		m->a |= ack;
		m->b |= ack & ~m->missing_on;
	} else if (!(value & ON)) {
		assert((m->protect_ack & axi) == axi);
		assert((value & (ISO | CLK_DIS | SRAM_PDN | RESET)) == (ISO | CLK_DIS | SRAM_PDN));
		m->a &= ~ack;
		m->b &= ~(ack & ~m->stuck_off);
		/* The larb's settings go with the power. */
		memset(m->larb[e], 0, sizeof(m->larb[e]));
	}
	m->ctl[e] = value & ~SRAM_ACK;
	if ((value & SRAM_PDN) && !(m->stuck_sram & ack))
		m->ctl[e] |= SRAM_ACK;
}

static int write_register(void *ctx, enum codec_region region, uint32_t off, uint32_t value)
{
	struct model *m = ctx;
	record(m, region, off, value);

	switch (region) {
	case CODEC_SPM:
		if (!off) {
			assert(value == 0x0b160001u);
			m->spm_clock = value & 1u;
		} else {
			write_island(m, engine(off), value);
		}
		break;
	case CODEC_INFRA:
		assert(value && (value & (value - 1)) == 0 && (value & (DEC_AXI | ENC_AXI)) == value);
		if (off == 0x2d4) {
			m->protect |= value;
			m->protect_ack |= value;
		} else {
			assert(off == 0x2d8);
			m->protect &= ~(value & ~m->stuck_clear);
			m->protect_ack &= ~(value & ~m->stuck_clear);
		}
		break;
	case CODEC_TOP:
		if (off == 0x08) {
			assert(value == BIT(25) || value == BIT(26));
			uint32_t lane = value == BIT(26) ? DEC_LANE : ENC_LANE;

			m->mux = (m->mux & ~lane) | (m->shadow & lane);
		} else {
			assert(off == 0xf4 || off == 0xf8);
			assert(!(value & 0x0f00) || (m->mux & BIT(15)));
			assert(!(value & 0x000f) || (m->mux & BIT(7)));
			if (off == 0xf4)
				m->shadow |= value;
			else
				m->shadow &= ~value;
		}
		break;
	case CODEC_DEC_GATE:
		live(m, CODEC_VDEC);
		assert(off == 0 || off == 4 || off == 8 || off == 12);
		assert(value == 1);
		if (off & 4)
			m->dec_gate[off / 8] &= ~value;
		else
			m->dec_gate[off / 8] |= value;
		break;
	case CODEC_ENC_GATE:
		live(m, CODEC_VENC);
		assert(off == 4 || off == 8);
		assert(value && (value & 0x111u) == value);
		if (off == 4)
			m->enc_gate |= value;
		else
			m->enc_gate &= ~value;
		break;
	case CODEC_PLL:
		assert(0 && "no codec PLL writes");
		break;
	}
	return 0;
}

static int set_floor(void *ctx, uint32_t uv)
{
	struct model *m = ctx;

	record(m, VOTE, 0, uv);
	if (m->reject_vote)
		return -1;
	assert(!(m->a & DEC_GS) || uv >= 550000);
	assert(!(m->a & ENC_GS) || uv >= 600000);
	assert(!(m->b & DEC_GS) || uv >= 550000);
	assert(!(m->b & ENC_GS) || uv >= 600000);
	m->uv = uv;
	return 0;
}

static void delay(void *ctx, unsigned us)
{
	(void)ctx;
	assert(us == 10 || us == 100);
}

static uint32_t *larb_port(struct model *m, unsigned block, uint32_t off)
{
	enum codec_engine engine = block == MMU_BLK_LARB4 ? CODEC_VDEC : CODEC_VENC;
	const unsigned ports = engine == CODEC_VDEC ? MMU_CODEC_PORTS_MAX : 13u;
	const uint32_t axi = engine == CODEC_VDEC ? DEC_AXI : ENC_AXI;

	assert(block == MMU_BLK_LARB4 || block == MMU_BLK_LARB7);
	assert(!(off & 3u));
	live(m, engine);
	assert(!(m->protect & axi));
	if (off == LARB_CMD_THRT || off == LARB_SW_FLAG || (off >= LARB_OSTDL(0) && off < LARB_OSTDL(ports)))
		return &m->larb_limit;
	assert(off >= LARB_PORT(0) && off < LARB_PORT(ports));
	return &m->larb[engine][(off - LARB_PORT(0)) / 4u];
}

static uint32_t larb_read(void *ctx, unsigned block, uint32_t off)
{
	return *larb_port(ctx, block, off);
}

static void larb_write(void *ctx, unsigned block, uint32_t off, uint32_t value)
{
	struct model *m = ctx;
	uint32_t *port = larb_port(m, block, off);

	if (off == LARB_PORT(5) && m->fail_route)
		return;
	/* A codec may be at a picture: never back to bypass with the power on. */
	assert((value & LARB_MMU_EN) || !(*port & LARB_MMU_EN) || port == &m->larb_limit);
	*port = value;
}

static int route(void *ctx, enum codec_engine engine, int enable)
{
	struct model *m = ctx;
	enum mmu_codec_engine portEngine = engine == CODEC_VDEC ? MMU_CODEC_VDEC : MMU_CODEC_VENC;

	record(m, ROUTE, engine, (uint32_t)enable);
	return mmu_codec_route(&m->mmu, portEngine, enable);
}

static struct codec_power init(struct model *m)
{
	static const struct codec_power_ops ops = {read_register, write_register, set_floor, delay, route};
	static const struct mmu_ops larb_ops = {.rd = larb_read, .wr = larb_write};

	/* 1.794 GHz. The selected divisors yield 179.4 MHz and 299 MHz. */
	*m = (struct model){.ctl = {OFF, OFF}, .a = DISP, .b = DISP,
			   .protect = DEC_AXI | ENC_AXI, .protect_ack = DEC_AXI | ENC_AXI,
			   .mux = INIT_MUX, .shadow = INIT_MUX, .pll = 69u << 14,
			   .dec_gate = {0x40, 0x20}, .enc_gate = 0x240};
	m->mmu = (struct mmu_core){.ops = &larb_ops, .ctx = m, .owned = 1};
	return (struct codec_power){.ops = &ops, .ctx = m};
}

static unsigned then(const struct model *m, unsigned first, int region, uint32_t off, uint32_t value)
{
	for (unsigned i = first; i < m->count; i++)
		if (m->trace[i].region == region && m->trace[i].offset == off && m->trace[i].value == value)
			return i + 1;
	assert(0 && "missing or out-of-order register write");
	return 0;
}

static void off(const struct model *m)
{
	assert(m->ctl[0] == OFF && m->ctl[1] == OFF);
	assert(m->a == DISP && m->b == DISP && m->uv == 0);
	assert(m->mux == INIT_MUX && m->shadow == INIT_MUX);
	assert(m->protect == (DEC_AXI | ENC_AXI) && m->protect_ack == m->protect);
	assert(m->dec_gate[0] == 0x40 && m->dec_gate[1] == 0x20 && m->enc_gate == 0x240);
	assert(!mmu_codec_routed(&m->mmu));
	for (unsigned port = 0; port < MMU_CODEC_PORTS_MAX; port++)
		assert(!m->larb[CODEC_VDEC][port] && !m->larb[CODEC_VENC][port]);
}

/* Not verified off: the table and the ports stay as the codec needs them. */
static void quarantined(const struct model *m, enum codec_engine e)
{
	assert(m->mmu.routed[e == CODEC_VDEC ? MMU_CODEC_VDEC : MMU_CODEC_VENC]);
	assert(m->uv >= (e == CODEC_VDEC ? 550000u : 600000u));
}

static void both_engines(void)
{
	struct model m;
	struct codec_power p = init(&m);

	assert(codec_power_get(&p, CODEC_VDEC, 3, 0) == CODEC_POWER_OK);
	assert(m.uv == 550000 && (m.mux & DEC_LANE) == 0x400 && (m.mux & ENC_LANE) == (INIT_MUX & ENC_LANE));
	unsigned i = then(&m, 0, VOTE, 0, 550000);
	i = then(&m, i, CODEC_TOP, 0xf4, 0x400);
	i = then(&m, i, CODEC_SPM, 0x340, OFF | BIT(2));
	i = then(&m, i, CODEC_SPM, 0x340, OFF | ON);
	i = then(&m, i, CODEC_DEC_GATE, 0, 1);
	i = then(&m, i, CODEC_DEC_GATE, 8, 1);
	i = then(&m, i, CODEC_SPM, 0x340, ON | RESET | SRAM_ACK);
	i = then(&m, i, CODEC_INFRA, 0x2d8, BIT(25));
	i = then(&m, i, CODEC_INFRA, 0x2d8, BIT(24));
	(void)then(&m, i, ROUTE, CODEC_VDEC, 1);

	assert(codec_power_get(&p, CODEC_VDEC, 4, 0) == CODEC_POWER_BUSY);
	assert(codec_power_put(&p, CODEC_VDEC, 4, 0) == CODEC_POWER_INVALID);
	assert(codec_power_get(&p, CODEC_VDEC, 4, 1) == CODEC_POWER_OK);
	assert(codec_power_get(&p, CODEC_VDEC, 4, 1) == CODEC_POWER_OK);
	assert(codec_power_put(&p, CODEC_VDEC, 3, 0) == CODEC_POWER_OK);
	assert(codec_power_put(&p, CODEC_VDEC, 4, 1) == CODEC_POWER_OK);
	assert(m.a & DEC_GS);
	assert(codec_power_get(&p, CODEC_VDEC, 4, 1) == CODEC_POWER_OK);

	i = m.count;
	assert(codec_power_get(&p, CODEC_VENC, 3, 0) == CODEC_POWER_OK);
	assert(m.uv == 600000 && (m.mux & ENC_LANE) == 2 && (m.mux & DEC_LANE) == 0x400);
	i = then(&m, i, VOTE, 0, 600000);
	i = then(&m, i, CODEC_TOP, 0xf4, 2);
	i = then(&m, i, CODEC_ENC_GATE, 4, 0x111);
	i = then(&m, i, CODEC_INFRA, 0x2d8, BIT(27));
	i = then(&m, i, CODEC_INFRA, 0x2d8, BIT(26));
	i = then(&m, i, ROUTE, CODEC_VENC, 1);
	assert(codec_power_put(&p, CODEC_VENC, 3, 0) == CODEC_POWER_OK);
	assert(m.uv == 550000 && (m.mux & DEC_LANE) == 0x400 && !(m.a & ENC_GS));
	i = then(&m, i, CODEC_INFRA, 0x2d4, BIT(26));
	i = then(&m, i, CODEC_INFRA, 0x2d4, BIT(27));
	i = then(&m, i, CODEC_SPM, 0x348, ON | RESET | SRAM_PDN);
	i = then(&m, i, CODEC_ENC_GATE, 8, 0x111);
	i = then(&m, i, CODEC_SPM, 0x348, OFF);
	i = then(&m, i, ROUTE, CODEC_VENC, 0);
	(void)then(&m, i, VOTE, 0, 550000);

	assert(codec_power_drop(&p, CODEC_VDEC, 4) == CODEC_POWER_OK);
	assert(codec_power_drop(&p, CODEC_VDEC, 4) == CODEC_POWER_OK);
	assert(codec_power_drain(&p) == CODEC_POWER_OK);
	off(&m);
}

static void power_failures(void)
{
	struct model m;
	struct codec_power p = init(&m);

	m.b |= DEC_GS;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_OFFLINE && m.count == 0);
	m.b = DISP;
	uint32_t pll = m.pll;
	m.pll = 0;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_OFFLINE && m.count == 0);
	m.pll = pll;
	m.reject_vote = 1;
	assert(codec_power_get(&p, CODEC_VENC, 1, 0) == CODEC_POWER_OFFLINE && m.count == 1);
	off(&m);

	p = init(&m);
	m.missing_on = DEC_GS;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_IO && !p.faulted);
	off(&m);
	m.missing_on = 0;
	m.stuck_clear = BIT(25);
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_IO && !p.faulted);
	off(&m);
	m.stuck_clear = 0;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_OK);
	assert(codec_power_get(&p, CODEC_VENC, 1, 1) == CODEC_POWER_OK);
	assert(codec_power_drain(&p) == CODEC_POWER_OK);
	off(&m);

	p = init(&m);
	assert(codec_power_get(&p, CODEC_VENC, 7, 0) == CODEC_POWER_OK);
	m.stuck_off = ENC_GS;
	assert(codec_power_put(&p, CODEC_VENC, 7, 0) == CODEC_POWER_IO);
	assert(p.faulted && m.uv == 600000 && m.b & ENC_GS && ! (m.a & ENC_GS));
	quarantined(&m, CODEC_VENC);
	unsigned before = m.count;
	assert(codec_power_drain(&p) == CODEC_POWER_IO && m.count == before);
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_IO && m.uv == 600000);

	p = init(&m);
	assert(codec_power_get(&p, CODEC_VDEC, 5, 0) == CODEC_POWER_OK);
	m.stuck_sram = DEC_GS;
	assert(codec_power_drain(&p) == CODEC_POWER_IO);
	assert(p.faulted && m.uv == 550000 && m.a & DEC_GS && (m.protect & DEC_AXI) == DEC_AXI);
	quarantined(&m, CODEC_VDEC);
	assert(m.larb[CODEC_VDEC][13] & LARB_MMU_EN);

	p = init(&m);
	m.fail_route = 1;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_IO && !p.faulted);
	off(&m);
	m.fail_route = 0;
	assert(codec_power_get(&p, CODEC_VDEC, 1, 0) == CODEC_POWER_OK);
	assert(codec_power_drain(&p) == CODEC_POWER_OK);
	off(&m);
}

int main(void)
{
	both_engines();
	power_failures();
	puts("codec power: VDEC/VENC clocks, Vcore and LARB routes, nested owners, rollback and quarantine passed");
	return 0;
}
