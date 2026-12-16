// SPDX-License-Identifier: GPL-2.0
#include "gce_core.h"

/* MT6789 GCE encodings from the stock CMDQ packet helper. */
enum {
	GCE_MASK = 0x02, GCE_POLL = 0x08, GCE_JUMP = 0x10, GCE_WFE = 0x20, GCE_EOC = 0x40,
	GCE_READ = 0x80, GCE_WRITE = 0x90, GCE_MASKED_WRITE = 0x91,
	GCE_LOGIC = 0xa0, GCE_JUMP_IF = 0xb0,
};
enum { GCE_ARG_A_REG = 4, GCE_ARG_B_REG = 2, GCE_ARG_C_REG = 1 };
enum { GCE_ADDR = 0, GCE_VALUE = 1, GCE_POLL_VALUE = 2, GCE_POLL_MASK = 3, GCE_LOGIC_AND = 11 };

struct address_window {
	uint32_t start, bytes;
	int write;
};

/* These are codec engines in the effective DT. Larb configuration and
 * clock or reset controllers remain under the power and IOMMU drivers. */
static const struct address_window decode_windows[] = {
	{0x16000000, 0x1000, 1}, {0x16020000, 0x1000, 1}, {0x16021000, 0x1000, 1},
	{0x16023000, 0x1000, 1}, {0x16025000, 0x4000, 1}, {0x1602f000, 0x1000, 0},
};
static const struct address_window encode_windows[] = {
	{0x17020000, 0x2000, 1},
};

/* The VCU ABI supplies a logical enum index. Resolve only names that
 * have a hardware event in the MT6789 VCU node. */
static int codec_event(uint32_t codec, uint64_t logical)
{
	static const uint16_t venc[] = {0x81, 0x82, 0x84, 0x85, 0, 0, 0, 0x89, 0x88};

	if (codec == VCU_VDEC)
		return logical <= 11 || logical == 15 ? (int)logical : VCU_GCE_DENIED;
	if (logical < 32 || logical - 32 >= sizeof(venc) / sizeof(*venc) || !venc[logical - 32])
		return VCU_GCE_DENIED;
	return venc[logical - 32];
}

struct emitter {
	uint64_t *words;
	uint64_t pa;
	unsigned count, max;
	int error;
};

int vcu_gce_thread(uint32_t codec, uint32_t core)
{
	if (codec == VCU_VDEC && !core)
		return 7;
	if (codec == VCU_VENC && core < 2)
		return core == 0 ? 12 : 23;
	return VCU_GCE_INVALID;
}

static int codec_reg(uint32_t codec, uint64_t addr, int write)
{
	const struct address_window *windows = codec == VCU_VDEC ? decode_windows : encode_windows;
	const unsigned count = codec == VCU_VDEC ? sizeof(decode_windows) / sizeof(*windows) :
						    sizeof(encode_windows) / sizeof(*windows);

	if (addr & 3)
		return 0;
	for (unsigned i = 0; i < count; i++)
		if (addr >= windows[i].start && addr - windows[i].start <= windows[i].bytes - 4)
			return !write || windows[i].write;
	return 0;
}

static int scratch(vcu_gce_owned_fn owns, void *ctx, uint64_t addr)
{
	return owns && !(addr & 3) && addr <= VCU_GCE_BUS_LIMIT - 4 && owns(ctx, addr, 4);
}

/* arg_c and arg_b are the low and high halves of the second word.
 * The first word packs arg_a, the sub-op, the type flags and the op. */
static void emit(struct emitter *e, unsigned op, unsigned sub, unsigned types, uint16_t arg, uint32_t value)
{
	if (e->error)
		return;
	if (e->count == e->max) {
		e->error = VCU_GCE_NOSPACE;
		return;
	}
	e->words[e->count++] = (uint64_t)op << 56 | (uint64_t)types << 53 |
		(uint64_t)sub << 48 | (uint64_t)arg << 32 | value;
}

static void assign(struct emitter *e, uint16_t reg, uint32_t value)
{
	emit(e, GCE_LOGIC, 0, GCE_ARG_A_REG, reg, value);
}

static uint16_t low_address(uint64_t addr)
{
	return (uint16_t)addr | 2u; /* indirect 48-bit address, aligned to 4 bytes */
}

static void read_addr(struct emitter *e, uint64_t addr, uint16_t dest)
{
	assign(e, GCE_ADDR, (uint32_t)(addr >> 16));
	emit(e, GCE_READ, GCE_ADDR, GCE_ARG_A_REG, dest, (uint32_t)low_address(addr) << 16);
}

static void read_poll(struct emitter *e, uint64_t addr, uint32_t value, uint32_t mask)
{
	/* Same read/mask/equal/back-branch as the vendor address poll. The
	 * controller job deadline bounds the wait. The only branch targets
	 * are inside this packet and are computed by the kernel. */
	assign(e, GCE_VALUE, value);
	assign(e, GCE_POLL_MASK, mask);
	unsigned loop = e->count;
	read_addr(e, addr, GCE_POLL_VALUE);
	if (mask != 0xffffffffu)
		emit(e, GCE_LOGIC, GCE_LOGIC_AND, GCE_ARG_A_REG | GCE_ARG_B_REG | GCE_ARG_C_REG,
		     GCE_POLL_VALUE, (GCE_POLL_VALUE << 16) | GCE_POLL_MASK);
	uint32_t after = (uint32_t)((e->pa + (e->count + 3ull) * 8) >> VCU_GCE_PC_SHIFT);
	assign(e, GCE_ADDR, after);
	emit(e, GCE_JUMP_IF, 0, GCE_ARG_A_REG | GCE_ARG_B_REG | GCE_ARG_C_REG,
	     GCE_ADDR, (GCE_POLL_VALUE << 16) | GCE_VALUE);
	emit(e, GCE_JUMP, 0, 0, 1, (uint32_t)((e->pa + (uint64_t)loop * 8) >> VCU_GCE_PC_SHIFT));
}

static int one_op(struct emitter *e, const struct mtkvcu_gce_op *o, uint32_t codec, uint32_t core,
		  vcu_gce_owned_fn owns, void *context)
{
	uint64_t addr = o->addr;
	uint32_t value = (uint32_t)o->data;
	unsigned masked = o->mask != 0xffffffffu;

	if (o->reserved[0] || o->reserved[1] || o->reserved[2])
		return VCU_GCE_INVALID;
	switch (o->opcode) {
	case CMD_READ:
		if (!codec_reg(codec, addr, 0))
			return VCU_GCE_DENIED;
		read_addr(e, addr, GCE_VALUE);
		break;
	case CMD_WRITE:
		if (!codec_reg(codec, addr, 1))
			return VCU_GCE_DENIED;
		assign(e, GCE_ADDR, (uint32_t)(addr >> 16));
		if (masked)
			emit(e, GCE_MASK, 0, 0, 0, ~o->mask);
		emit(e, masked ? GCE_MASKED_WRITE : GCE_WRITE, GCE_ADDR, 0, low_address(addr), value);
		break;
	case CMD_POLL_REG: {
		unsigned gpr = core == 0 ? 10 : 11;

		if (!codec_reg(codec, addr, 0))
			return VCU_GCE_DENIED;
		if (masked)
			emit(e, GCE_MASK, 0, 0, 0, ~o->mask);
		emit(e, GCE_MASK, gpr, GCE_ARG_A_REG, 0, (uint32_t)addr);
		emit(e, GCE_POLL, gpr, GCE_ARG_A_REG, (uint16_t)masked, value);
		break;
	}
	case CMD_WAIT_EVENT: {
		int event = codec_event(codec, o->data);

		if (event < 0)
			return event;
		emit(e, GCE_WFE, 0, 0, (uint16_t)event, 0x80008001u);
		break;
	}
	case CMD_MEM_MV:
		if ((!codec_reg(codec, addr, 0) && !scratch(owns, context, addr)) ||
		    !scratch(owns, context, o->data))
			return VCU_GCE_DENIED;
		read_addr(e, addr, GCE_VALUE);
		assign(e, GCE_ADDR, (uint32_t)(o->data >> 16));
		emit(e, GCE_WRITE, GCE_ADDR, GCE_ARG_B_REG, low_address(o->data), (uint32_t)GCE_VALUE << 16);
		break;
	case CMD_POLL_ADDR:
		if (!codec_reg(codec, addr, 0) && !scratch(owns, context, addr))
			return VCU_GCE_DENIED;
		read_poll(e, addr, value, o->mask);
		break;
	default:
		return VCU_GCE_DENIED;
	}
	return e->error;
}

int vcu_gce_compile(const struct mtkvcu_gce_submit *request, const struct mtkvcu_gce_op *ops,
		    vcu_gce_owned_fn owns, void *context, uint64_t packet_pa,
		    uint64_t *words, unsigned capacity, unsigned *used)
{
	struct emitter e = {words, packet_pa, 0, capacity, 0};

	if (!used)
		return VCU_GCE_INVALID;
	*used = 0;
	if (!request || (!ops && request->count) || !words || !capacity || capacity > VCU_GCE_MAX_WORDS ||
	    !request->handle || request->count > VCODEC_CMDQ_CMD_MAX ||
	    !packet_pa || (packet_pa & (VCU_GCE_WORD_BYTES - 1u)) ||
	    packet_pa >= VCU_GCE_BUS_LIMIT - (uint64_t)capacity * VCU_GCE_WORD_BYTES ||
	    vcu_gce_thread(request->codec, request->core) < 0)
		return VCU_GCE_INVALID;
	for (unsigned i = 0; i < request->count; i++) {
		int r = one_op(&e, &ops[i], request->codec, request->core, owns, context);

		if (r)
			return r;
	}
	emit(&e, GCE_EOC, 0, 0, 0, 1);
	emit(&e, GCE_JUMP, 0, 0, 0, 1);
	if (e.error)
		return e.error;
	*used = e.count;
	return VCU_GCE_OK;
}
