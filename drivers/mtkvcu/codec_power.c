/* SPDX-License-Identifier: GPL-2.0 */
#include "codec_power.h"

/* MT6789 scpsys: VDEC/VENC are children of DISP. The SPM broker pins
 * that parent. The rest of the sequence follows the stock island tables. */
#define SPM_CLOCK 0x000u
#define SPM_KEY 0x0b160000u
#define STATUS_A 0x16cu
#define STATUS_B 0x170u
#define RESET_B (1u << 0)
#define ISO (1u << 1)
#define ON (1u << 2)
#define ON2 (1u << 3)
#define CLK_DIS (1u << 4)
#define SRAM_PDN (1u << 8)
#define SRAM_ACK (1u << 12)
#define PROTECT_ENABLE 0x2d0u
#define PROTECT_SET 0x2d4u
#define PROTECT_CLEAR 0x2d8u
#define PROTECT_ACK 0x2ecu
#define TOP_MUX 0xf0u
#define TOP_SET 0xf4u
#define TOP_CLEAR 0xf8u
#define TOP_UPDATE 0x08u
#define MAINPLL_CONTROL 0x340u
#define MAINPLL_PCW 0x344u
#define MAINPLL_POWER 0x34cu
#define MAINPLL_READY ((1u << 23) | 1u)
#define POLL_US 10u
#define POLL_COUNT 2000u

struct gate {
	uint32_t status, set, clear, mask;
};

struct domain {
	uint32_t ctl, status, protection, top_update;
	unsigned shift, selector, divisor;
	enum codec_region gates;
	struct gate local[2];
	uint32_t rate[4];
};

static const struct domain domains[] = {
	/* VDEC clock and larb4 APB use vdec_ck. Select mainpll_d5_d2. */
	{ 0x340, 1u << 16, 1u << 24, 1u << 26, 8, 4, 10, CODEC_DEC_GATE,
	  { {0x0, 0x0, 0x4, 1}, {0x8, 0x8, 0xc, 1} },
	  {218000000, 312000000, 416000000, 546000000} },
	/* VENC and larb7's clocks use venc_ck. Select mainpll_d6.
	 * larb7's SMI clock is named JPGENC in the clock controller. */
	{ 0x348, 1u << 18, 1u << 26, 1u << 25, 0, 2, 6, CODEC_ENC_GATE,
	  { {0x0, 0x4, 0x8, 0x111}, {0, 0, 0, 0} },
	  {249000000, 364000000, 458000000, 624000000} },
};

static int read_word(struct codec_power *p, enum codec_region region, uint32_t offset, uint32_t *value)
{
	return p->ops->read(p->ctx, region, offset, value) || *value == 0xffffffffu;
}

static int write_word(struct codec_power *p, enum codec_region region, uint32_t offset, uint32_t value)
{
	return p->ops->write(p->ctx, region, offset, value);
}

static int bits(struct codec_power *p, enum codec_region region, uint32_t off, uint32_t mask, uint32_t want)
{
	uint32_t live;

	return !read_word(p, region, off, &live) && (live & mask) == want;
}

static int wait_bits(struct codec_power *p, enum codec_region region, uint32_t off, uint32_t mask, uint32_t want)
{
	for (unsigned i = 0; i < POLL_COUNT; i++) {
		uint32_t live;
		if (read_word(p, region, off, &live))
			return -1;
		if ((live & mask) == want)
			return 0;
		p->ops->delay_us(p->ctx, POLL_US);
	}
	return -1;
}

static int ctl_bits(struct codec_power *p, const struct domain *d, uint32_t mask, uint32_t want)
{
	uint32_t live;

	if (read_word(p, CODEC_SPM, d->ctl, &live))
		return -1;
	uint32_t next = (live & ~mask) | want;
	return (next != live && write_word(p, CODEC_SPM, d->ctl, next)) ? -1 : 0;
}

static int power_status(struct codec_power *p, const struct domain *d, uint32_t want)
{
	for (unsigned i = 0; i < POLL_COUNT; i++) {
		uint32_t a, b;
		if (read_word(p, CODEC_SPM, STATUS_A, &a) || read_word(p, CODEC_SPM, STATUS_B, &b))
			return -1;
		if (((a | b) & d->status) == want && ((a & b) & d->status) == want)
			return 0;
		p->ops->delay_us(p->ctx, POLL_US);
	}
	return -1;
}

/* Change only this lane. Gate before reparenting, and verify each update. */
static int top_gate(struct codec_power *p, const struct domain *d, int close)
{
	uint32_t gate = 0x80u << d->shift;
	if (bits(p, CODEC_TOP, TOP_MUX, gate, close ? gate : 0u))
		return 0;
	return (write_word(p, CODEC_TOP, close ? TOP_SET : TOP_CLEAR, gate) ||
		write_word(p, CODEC_TOP, TOP_UPDATE, d->top_update) ||
		wait_bits(p, CODEC_TOP, TOP_MUX, gate, close ? gate : 0u)) ? -1 : 0;
}

static int top_clock(struct codec_power *p, const struct domain *d, uint32_t lane)
{
	uint32_t live, mask = 0x0fu << d->shift, wanted = (lane << d->shift) & mask;

	if (read_word(p, CODEC_TOP, TOP_MUX, &live))
		return -1;
	if ((live & mask) != wanted) {
		if (top_gate(p, d, 1) ||
		    write_word(p, CODEC_TOP, TOP_CLEAR, mask) ||
		    (wanted && write_word(p, CODEC_TOP, TOP_SET, wanted)) ||
		    write_word(p, CODEC_TOP, TOP_UPDATE, d->top_update) ||
		    wait_bits(p, CODEC_TOP, TOP_MUX, mask, wanted))
			return -1;
	}
	return top_gate(p, d, !!(lane & 0x80u));
}

/* Main PLL is shared. Read its current divider and request the first
 * stock voltage whose OPP covers the selected rate. Do not retune it. */
static uint32_t required_floor(struct codec_power *p, const struct domain *d)
{
	static const uint32_t voltage[] = {550000, 600000, 650000, 725000};
	uint32_t control, pcw, power;
	uint64_t numerator, denominator;

	if (read_word(p, CODEC_PLL, MAINPLL_CONTROL, &control) ||
	    read_word(p, CODEC_PLL, MAINPLL_PCW, &pcw) ||
	    read_word(p, CODEC_PLL, MAINPLL_POWER, &power) ||
	    (control & MAINPLL_READY) != MAINPLL_READY || (power & 3u) != 1u ||
	    !(pcw & 0x3fffffu))
		return 0;
	numerator = (uint64_t)26000000 * (pcw & 0x3fffffu);
	denominator = (uint64_t)d->divisor << (14 + ((pcw >> 24) & 7u));
	for (unsigned i = 0; i < 4; i++)
		if (numerator <= (uint64_t)d->rate[i] * denominator)
			return voltage[i];
	return 0;
}

static int vote(struct codec_power *p, uint32_t uv)
{
	if (uv != p->floor_uv && p->ops->floor(p->ctx, uv))
		return -1;
	p->floor_uv = uv;
	return 0;
}

/* AXI protection is asserted in stock order and released in reverse.
 * MT6789 ignores clear ACKs, so read back the enable bits on release. */
static int protect(struct codec_power *p, const struct domain *d, int close)
{
	uint32_t first = d->protection, second = first << 1;

	for (unsigned i = 0; i < 2; i++) {
		uint32_t mask = (i == 0) == !!close ? first : second;
		uint32_t alias = close ? PROTECT_SET : PROTECT_CLEAR;
		uint32_t status = close ? PROTECT_ACK : PROTECT_ENABLE;
		if (write_word(p, CODEC_INFRA, alias, mask) ||
		    wait_bits(p, CODEC_INFRA, status, mask, close ? mask : 0u))
			return -1;
	}
	return 0;
}

static int gate_bits(struct codec_power *p, const struct domain *d, unsigned index, uint32_t want)
{
	const struct gate *g = &d->local[index];
	uint32_t live, set, clear;

	if (read_word(p, d->gates, g->status, &live))
		return -1;
	set = want & ~live;
	clear = live & g->mask & ~want;
	if ((set && write_word(p, d->gates, g->set, set)) ||
	    (clear && write_word(p, d->gates, g->clear, clear)))
		return -1;
	return wait_bits(p, d->gates, g->status, g->mask, want);
}

/* Undo only changes belonging to this lease; never drop Vcore while the
 * island is live or protection/reset could not be verified. */
static int island_off(struct codec_power *p, enum codec_engine engine)
{
	const struct domain *d = &domains[engine];
	struct codec_island *s = &p->island[engine];

	/* The larb registers need the live island. The caller quiesces
	 * frame submission before releasing its hardware lock. */
	if (s->route_pending) {
		if (power_status(p, d, d->status) || p->ops->route(p->ctx, engine, 0)) {
			(void)protect(p, d, 1);
			return -1;
		}
		s->route_pending = 0;
	}
	if (s->domain_written) {
		if (protect(p, d, 1))
			return -1;
		if (s->sram_written &&
		    (ctl_bits(p, d, SRAM_PDN, SRAM_PDN) ||
		     wait_bits(p, CODEC_SPM, d->ctl, SRAM_ACK, SRAM_ACK)))
			return -1;
		/* These local registers were accessed only after both ON ACKs. */
		if (s->gates_read && power_status(p, d, d->status))
			return -1;
		for (unsigned i = s->gates_read; i > 0; i--)
			if (gate_bits(p, d, i - 1, s->gate_saved[i - 1]))
				return -1;
		if (ctl_bits(p, d, ISO, ISO) || ctl_bits(p, d, RESET_B, 0) ||
		    ctl_bits(p, d, CLK_DIS, CLK_DIS) || ctl_bits(p, d, ON, 0) ||
		    ctl_bits(p, d, ON2, 0) || power_status(p, d, 0))
			return -1;
	}
	if (s->mux_changed && top_clock(p, d, s->mux_saved))
		return -1;
	s->domain_written = s->sram_written = s->gates_read = s->mux_changed = 0;
	return 0;
}

static int enable_island(struct codec_power *p, const struct domain *d, struct codec_island *s)
{
	uint32_t clock;

	s->mux_changed = 1;
	if (top_clock(p, d, d->selector) || read_word(p, CODEC_SPM, SPM_CLOCK, &clock) ||
	    (!(clock & 1u) && write_word(p, CODEC_SPM, SPM_CLOCK, SPM_KEY | (clock & 0xffffu) | 1u)))
		return -1;
	s->domain_written = 1;
	if (ctl_bits(p, d, ON, ON) || ctl_bits(p, d, ON2, ON2) || power_status(p, d, d->status))
		return -1;
	p->ops->delay_us(p->ctx, 100);
	if (ctl_bits(p, d, CLK_DIS, 0) || ctl_bits(p, d, ISO, 0) ||
	    ctl_bits(p, d, RESET_B, RESET_B))
		return -1;
	for (unsigned i = 0; i < 2 && d->local[i].mask; i++) {
		uint32_t live;
		if (read_word(p, d->gates, d->local[i].status, &live))
			return -1;
		s->gate_saved[i] = live & d->local[i].mask;
		s->gates_read++;
		if (gate_bits(p, d, i, d->local[i].mask))
			return -1;
	}
	s->sram_written = 1;
	if (ctl_bits(p, d, SRAM_PDN, 0) ||
	    wait_bits(p, CODEC_SPM, d->ctl, SRAM_ACK, 0) || protect(p, d, 0))
		return -1;
	return 0;
}

static int island_on(struct codec_power *p, enum codec_engine engine)
{
	const struct domain *d = &domains[engine];
	struct codec_island *s = &p->island[engine];
	const uint32_t ctl_mask = RESET_B | ISO | ON | ON2 | CLK_DIS | SRAM_PDN;
	const uint32_t off = ISO | CLK_DIS | SRAM_PDN;
	const uint32_t protection = d->protection | (d->protection << 1);
	uint32_t a, b, mux, uv, previous = p->floor_uv;
	int result;

	if (read_word(p, CODEC_SPM, STATUS_A, &a) || read_word(p, CODEC_SPM, STATUS_B, &b))
		return CODEC_POWER_IO;
	if (!(a & b & (1u << 21)) || (a | b) & d->status ||
	    !bits(p, CODEC_SPM, d->ctl, ctl_mask, off) ||
	    !bits(p, CODEC_INFRA, PROTECT_ENABLE, protection, protection) ||
	    !bits(p, CODEC_INFRA, PROTECT_ACK, protection, protection))
		return CODEC_POWER_OFFLINE;
	if (read_word(p, CODEC_TOP, TOP_MUX, &mux))
		return CODEC_POWER_IO;
	uv = required_floor(p, d);
	if (!uv || (uv > previous && vote(p, uv)))
		return CODEC_POWER_OFFLINE;

	s->mux_saved = (mux >> d->shift) & 0x8fu;
	result = enable_island(p, d, s);
	if (!result) {
		/* The larb is accessible after releasing bus protection. Keep
		 * a journal even when only some port writes completed. */
		s->route_pending = 1;
		result = p->ops->route(p->ctx, engine, 1);
	}
	if (result) {
		if (island_off(p, engine) || vote(p, previous))
			p->faulted = 1;
		return CODEC_POWER_IO;
	}
	s->floor_uv = uv;
	return CODEC_POWER_OK;
}

static int stop_island(struct codec_power *p, enum codec_engine engine)
{
	enum codec_engine other = engine == CODEC_VDEC ? CODEC_VENC : CODEC_VDEC;

	if (island_off(p, engine) || vote(p, p->island[other].floor_uv)) {
		p->faulted = 1;
		return CODEC_POWER_IO;
	}
	p->island[engine].floor_uv = 0;
	return CODEC_POWER_OK;
}

static struct codec_hold *idle_slot(struct codec_island *s, uint32_t owner, int allocate)
{
	struct codec_hold *free_slot = 0;

	for (unsigned i = 0; i < CODEC_KEEPERS; i++) {
		struct codec_hold *hold = &s->idle[i];

		if (hold->owner == owner)
			return hold;
		if (allocate && !hold->owner && !free_slot)
			free_slot = hold;
	}
	return free_slot;
}

int codec_power_get(struct codec_power *p, enum codec_engine engine, uint32_t owner, int power_only)
{
	struct codec_hold *hold = 0;
	int result;

	if (!owner || (unsigned)engine >= CODEC_ENGINES)
		return CODEC_POWER_INVALID;
	if (p->faulted)
		return CODEC_POWER_IO;
	struct codec_island *s = &p->island[engine];
	if (power_only) {
		hold = idle_slot(s, owner, 1);
		if (!hold || hold->refs == 0xffffffffu)
			return CODEC_POWER_BUSY;
	} else if (s->active_owner) {
		return CODEC_POWER_BUSY;
	}
	if (!s->floor_uv && (result = island_on(p, engine)) != CODEC_POWER_OK)
		return result;
	if (hold) {
		hold->owner = owner;
		hold->refs++;
	} else {
		s->active_owner = owner;
	}
	return CODEC_POWER_OK;
}

static int have_owner(const struct codec_island *s)
{
	if (s->active_owner)
		return 1;
	for (unsigned i = 0; i < CODEC_KEEPERS; i++)
		if (s->idle[i].owner)
			return 1;
	return 0;
}

int codec_power_put(struct codec_power *p, enum codec_engine engine, uint32_t owner, int power_only)
{
	struct codec_hold *hold = 0;
	uint32_t *slot;

	if (!owner || (unsigned)engine >= CODEC_ENGINES)
		return CODEC_POWER_INVALID;
	if (p->faulted)
		return CODEC_POWER_IO;
	struct codec_island *s = &p->island[engine];
	slot = &s->active_owner;
	if (power_only) {
		hold = idle_slot(s, owner, 0);
		if (!hold)
			return CODEC_POWER_INVALID;
		if (hold->refs > 1u) {
			hold->refs--;
			return CODEC_POWER_OK;
		}
		slot = &hold->owner;
	}
	if (*slot != owner)
		return CODEC_POWER_INVALID;
	*slot = 0;
	if (!have_owner(s) && stop_island(p, engine) != CODEC_POWER_OK) {
		*slot = owner;
		return CODEC_POWER_IO;
	}
	if (hold)
		hold->refs = 0;
	return CODEC_POWER_OK;
}

int codec_power_drop(struct codec_power *p, enum codec_engine engine, uint32_t owner)
{
	if (!owner || (unsigned)engine >= CODEC_ENGINES)
		return CODEC_POWER_INVALID;
	struct codec_island *s = &p->island[engine];
	if (s->active_owner == owner && codec_power_put(p, engine, owner, 0))
		return CODEC_POWER_IO;
	struct codec_hold *hold = idle_slot(s, owner, 0);
	if (!hold)
		return CODEC_POWER_OK;
	uint32_t refs = hold->refs;
	hold->refs = 1;
	int result = codec_power_put(p, engine, owner, 1);
	if (result)
		hold->refs = refs;
	return result;
}

int codec_power_drain(struct codec_power *p)
{
	if (p->faulted)
		return CODEC_POWER_IO;
	for (unsigned i = 0; i < CODEC_ENGINES; i++) {
		struct codec_island *s = &p->island[i];
		if (s->floor_uv && stop_island(p, (enum codec_engine)i))
			return CODEC_POWER_IO;
		s->active_owner = 0;
		for (unsigned j = 0; j < CODEC_KEEPERS; j++) {
			s->idle[j].owner = 0;
			s->idle[j].refs = 0;
		}
	}
	return CODEC_POWER_OK;
}
