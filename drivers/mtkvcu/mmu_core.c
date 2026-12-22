// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 multimedia IOMMU and its larb port switches (mmu_core.h),
 * following MediaTek's mtk_iommu.c (mt6789_data: OUT_ORDER_WR_EN,
 * NOT_STD_AXI_MODE, WR_THROT_EN, IOVA_34_EN, SHARE_PGTABLE,
 * 35-bit output addresses), io-pgtable-arm-v7s.c with ARM_NS, NO_PERMS
 * and ARM_MTK_EXT, and mtk-smi.c.
 *
 * Callers serialize everything here except mmu_disp_ports, mmu_disp_faults
 * and mmu_isr, which may run at any time against the rest (mmu_isr not
 * against mmu_isr_resume).
 */
#include "mmu_core.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define AOR(p, v) InterlockedOr((volatile LONG *)(p), (LONG)(v))
#define AAND(p, v) InterlockedAnd((volatile LONG *)(p), (LONG)(v))
#define AINC(p) InterlockedIncrement((volatile LONG *)(p))
#define ASET(p, v) InterlockedExchange((volatile LONG *)(p), (LONG)(v))
#define AGET(p) InterlockedCompareExchange((volatile LONG *)(p), 0, 0)
#else
#define AOR(p, v) __atomic_fetch_or((p), (int32_t)(v), __ATOMIC_SEQ_CST)
#define AAND(p, v) __atomic_fetch_and((p), (int32_t)(v), __ATOMIC_SEQ_CST)
#define AINC(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define ASET(p, v) __atomic_exchange_n((p), (int32_t)(v), __ATOMIC_SEQ_CST)
#define AGET(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#endif

#define RD(m, b, o) ((m)->ops->rd((m)->ctx, (b), (o)))
#define WR(m, b, o, v) ((m)->ops->wr((m)->ctx, (b), (o), (v)))

/* The ports the display lease switches: larb0 ports 1, 2 (OVL0's header
 * and pixels), larb1 ports 0, 1 (OVL0_2L's). */
static const struct {
	unsigned blk, port;
} disp_port[4] = {
	{ MMU_BLK_LARB0, 1 }, { MMU_BLK_LARB0, 2 }, { MMU_BLK_LARB1, 0 }, { MMU_BLK_LARB1, 1 },
};

static uint32_t mtk_pa_bits(uint64_t pa)
{
	return ((pa >> 32) & 1 ? 1u << 9 : 0) | ((pa >> 33) & 1 ? 1u << 4 : 0) | ((pa >> 34) & 1 ? 1u << 5 : 0);
}

/* A 4 KiB page: nG, S, TEX 1, small page; no permission bits (NO_PERMS),
 * physical address bits 34:32 in bits 5, 4 and 9 (ARM_MTK_EXT). */
uint32_t mmu_pte_page(uint64_t pa)
{
	return ((uint32_t)pa & 0xfffff000u) | 0xc42u | mtk_pa_bits(pa);
}

/* Stock table pointers are 32-bit. Leaf entries carry the extended PA. */
uint32_t mmu_pte_table(uint64_t pa)
{
	return ((uint32_t)pa & 0xfffffc00u) | 0x1u | 0x8u;
}

uint32_t mmu_ttbr(uint64_t pa)
{
	return (uint32_t)pa;
}

void mmu_core_init(struct mmu_core *m, const struct mmu_ops *ops, void *ctx, volatile uint32_t *l1, uint64_t l1_pa,
		   volatile uint32_t *l2, uint64_t l2_pa, unsigned l2_count, unsigned short *l2_of, uint8_t *l2_used,
		   uint64_t prot_pa)
{
	unsigned i;

	for (i = 0; i < sizeof(*m); i++)
		((unsigned char *)m)[i] = 0;
	m->ops = ops;
	m->ctx = ctx;
	m->l1 = l1;
	m->l1_pa = l1_pa;
	m->l2 = l2;
	m->l2_pa = l2_pa;
	m->l2_count = l2_count;
	m->l2_of = l2_of;
	m->l2_used = l2_used;
	m->prot_pa = prot_pa;
	for (i = 0; i < MMU_L1_ENTRIES; i++) {
		l1[i] = 0;
		l2_of[i] = 0;
	}
	for (i = 0; i < l2_count; i++)
		l2_used[i] = 0;
}

void mmu_snapshot(struct mmu_core *m, struct mmu_boot *b)
{
	unsigned i;

	b->pt_base = RD(m, MMU_BLK_IOMMU, MMU_PT_BASE);
	b->ctrl = RD(m, MMU_BLK_IOMMU, MMU_CTRL);
	b->int_control0 = RD(m, MMU_BLK_IOMMU, MMU_INT_CONTROL0);
	b->int_main = RD(m, MMU_BLK_IOMMU, MMU_INT_MAIN_CONTROL);
	b->fault_st1 = RD(m, MMU_BLK_IOMMU, MMU_FAULT_ST1);
	b->misc_ctrl = RD(m, MMU_BLK_IOMMU, MMU_MISC_CTRL);
	for (i = 0; i < 4; i++)
		b->port[i] = RD(m, disp_port[i].blk, LARB_PORT(disp_port[i].port));
}

/* A table someone set up is used only if a port translates through it.
 * The display's ports are the only ones powered with DISP; the video
 * larbs come out of reset when their domains power on. Their memory is
 * not known to be kept from Windows, so such a table is never written to
 * or replaced while a port uses it. */
int mmu_verdict(const struct mmu_boot *b)
{
	unsigned i;

	if (b->pt_base == 0)
		return MMU_VERDICT_OWN;
	for (i = 0; i < 4; i++)
		if (b->port[i] & LARB_MMU_EN)
			return MMU_VERDICT_RUNNING;
	return MMU_VERDICT_OWN;
}

/* mtk_iommu_bk0_intr_en: on, with a new count, or off. */
static void isr_enable(struct mmu_core *m, int on)
{
	m->isr_counting = 0;
	m->isr_paused = !on;
	WR(m, MMU_BLK_IOMMU, MMU_INT_CONTROL0, on ? MMU_INT_CONTROL0_EN : 0);
	WR(m, MMU_BLK_IOMMU, MMU_INT_MAIN_CONTROL, on ? MMU_INT_MAIN_EN : 0);
}

/* PT_BASE read back as our table. The first level is on a 64 KiB boundary;
 * the bits below read as the IOMMU likes (0x4 with no table on the tablet). */
static int taken(const struct mmu_core *m)
{
	return !((m->pt_live ^ mmu_ttbr(m->l1_pa)) & ~(MMU_L1_BYTES - 1u));
}

/* DISP kept its power since program(). */
static int running(struct mmu_core *m)
{
	return taken(m) && RD(m, MMU_BLK_IOMMU, MMU_PT_BASE) == m->pt_live;
}

static int program(struct mmu_core *m)
{
	uint32_t v;

	v = RD(m, MMU_BLK_IOMMU, MMU_CTRL) | MMU_CTRL_TF_PROT_TO_PROGRAM | MMU_CTRL_MON_EN;
	WR(m, MMU_BLK_IOMMU, MMU_CTRL, v);
	WR(m, MMU_BLK_IOMMU, MMU_DCM_DIS, 0);
	v = RD(m, MMU_BLK_IOMMU, MMU_WR_LEN_CTRL) & ~MMU_WR_THROT_DIS;
	WR(m, MMU_BLK_IOMMU, MMU_WR_LEN_CTRL, v);
	v = RD(m, MMU_BLK_IOMMU, MMU_MISC_CTRL) & ~(MMU_MISC_STD_AXI | MMU_MISC_IN_ORDER_WR);
	WR(m, MMU_BLK_IOMMU, MMU_MISC_CTRL, v);
	isr_enable(m, 1);
	WR(m, MMU_BLK_IOMMU, MMU_IVRP_PADDR, (uint32_t)m->prot_pa);
	m->ops->sync(m->ctx);
	WR(m, MMU_BLK_IOMMU, MMU_PT_BASE, mmu_ttbr(m->l1_pa));
	m->pt_live = RD(m, MMU_BLK_IOMMU, MMU_PT_BASE);
	(void)mmu_flush_all(m);
	ASET(&m->codec_fault, 0);
	if (taken(m))
		return MMU_OK;
	isr_enable(m, 0);
	return MMU_E_IO;
}

/* A port's word as the lease wants it: bank 0 (the display's domain). */
static void write_port(struct mmu_core *m, unsigned i, int translate)
{
	WR(m, disp_port[i].blk, LARB_PORT(disp_port[i].port), m->port_base[i] | (translate ? LARB_MMU_EN : 0));
}

/* Write OVL's ports from the wanted state until it holds still. */
static void apply_ovl(struct mmu_core *m, uint32_t ovl)
{
	int32_t want, again;
	unsigned n = 0;

	do {
		want = AGET(&m->disp.ports);
		write_port(m, 2 * ovl, (want >> ovl) & 1);
		write_port(m, 2 * ovl + 1, (want >> ovl) & 1);
		again = AGET(&m->disp.ports);
	} while (((want ^ again) >> ovl & 1) && ++n < 4);
}

static int table_range(uint64_t pa, uint64_t bytes, uint32_t alignment)
{
	return bytes && pa < MMU_TABLE_PA_LIMIT && bytes <= MMU_TABLE_PA_LIMIT - pa &&
	       !(pa & (alignment - 1u));
}

int mmu_take(struct mmu_core *m, const struct mmu_boot *b)
{
	unsigned i;
	int r;

	if (m->owned)
		return MMU_E_STATE;
	if (mmu_verdict(b) != MMU_VERDICT_OWN)
		return MMU_E_BUSY;
	if (!table_range(m->l1_pa, MMU_L1_BYTES, MMU_L1_BYTES) ||
	    !table_range(m->l2_pa, (uint64_t)m->l2_count * MMU_L2_BYTES, MMU_L2_BYTES) ||
	    !table_range(m->prot_pa, MMU_PAGE, MMU_PAGE))
		return MMU_E_RANGE;
	for (i = 0; i < 4; i++)
		m->port_base[i] = b->port[i] & ~(LARB_MMU_EN | LARB_BANK_MASK);
	r = program(m);
	ASET(&m->codec_stale, 0);
	m->owned = r == MMU_OK;
	if (r)
		WR(m, MMU_BLK_IOMMU, MMU_PT_BASE, 0);
	return r;
}

int mmu_restore(struct mmu_core *m)
{
	uint32_t o;
	int r;

	if (!m->owned)
		return MMU_E_STATE;
	if (mmu_codec_routed(m))
		return MMU_E_BUSY;
	if (running(m)) {
		/* The display may be translating: only what sleep left behind. */
		isr_enable(m, 1);
		mmu_codec_recover(m);
	} else {
		m->losses++;
		r = program(m);
		if (r)
			return r;
	}
	for (o = 0; o < MMU_DISP_OVLS; o++)
		apply_ovl(m, o);
	return MMU_OK;
}

int mmu_drop(struct mmu_core *m)
{
	unsigned i;

	if (mmu_codec_routed(m))
		return MMU_E_BUSY;
	if (!m->owned)
		return MMU_OK;
	ASET(&m->disp.ports, 0);
	for (i = 0; i < 4; i++)
		write_port(m, i, 0);
	isr_enable(m, 0);
	WR(m, MMU_BLK_IOMMU, MMU_PT_BASE, 0);
	(void)mmu_flush_all(m);
	m->pt_live = 0;
	m->owned = 0;
	return MMU_OK;
}

int mmu_flush_all(struct mmu_core *m)
{
	WR(m, MMU_BLK_IOMMU, MMU_INV_SEL, 3);
	WR(m, MMU_BLK_IOMMU, MMU_INVALIDATE, MMU_INV_ALL);
	return MMU_OK;
}

static uint32_t tlb_addr(uint64_t iova)
{
	return ((uint32_t)iova & 0xfffff000u) | (uint32_t)(iova >> 32);
}

int mmu_flush_range(struct mmu_core *m, uint64_t iova, uint64_t bytes)
{
	unsigned i;

	if (!bytes)
		return MMU_OK;
	m->ops->sync(m->ctx);
	WR(m, MMU_BLK_IOMMU, MMU_INV_SEL, 3);
	WR(m, MMU_BLK_IOMMU, MMU_INVLD_START, tlb_addr(iova));
	WR(m, MMU_BLK_IOMMU, MMU_INVLD_END, tlb_addr(iova + bytes - 1));
	WR(m, MMU_BLK_IOMMU, MMU_INVALIDATE, MMU_INV_RANGE);
	for (i = 0; i < MMU_INV_POLLS; i++) {
		if (RD(m, MMU_BLK_IOMMU, MMU_CPE_DONE)) {
			WR(m, MMU_BLK_IOMMU, MMU_CPE_DONE, 0);
			return MMU_OK;
		}
		m->ops->udelay(m->ctx, MMU_INV_POLL_US);
	}
	/* As the stock driver: clear the status and drop everything. The
	 * caller is told: nothing says when that is done. */
	WR(m, MMU_BLK_IOMMU, MMU_CPE_DONE, 0);
	(void)mmu_flush_all(m);
	return MMU_E_TIMEOUT;
}

int mmu_isr(struct mmu_core *m, uint64_t now_ms)
{
	uint32_t st0, st1, va = 0, id = 0;
	uint64_t iova;

	if (!m->owned)
		return MMU_ISR_NONE;
	st0 = RD(m, MMU_BLK_IOMMU, MMU_FAULT_ST0);
	st1 = RD(m, MMU_BLK_IOMMU, MMU_FAULT_ST1);
	for (unsigned unit = 0; unit < 2; unit++) {
		if (!(st1 & (1u << (7 * unit))))
			continue;
		id = RD(m, MMU_BLK_IOMMU, unit ? MMU1_INT_ID : MMU0_INT_ID);
		va = RD(m, MMU_BLK_IOMMU, unit ? MMU1_FAULT_VA : MMU0_FAULT_VA);
		iova = (va & 0xfffff000u) | ((uint64_t)((va >> 9) & 7u) << 32);
		if ((iova >> 32) == MMU_CODEC_BANK)
			ASET(&m->codec_fault, 1);
		else if (iova < MMU_DISP_LIMIT && m->disp.held) {
			ASET(&m->disp.last_iova, (uint32_t)iova);
			AINC(&m->disp.faults);
		}
	}
	if (st0 || st1) {
		m->faults++;
		m->last_st1 = st1;
		m->last_va = va;
		m->last_id = id;
	}
	/* The line is level triggered and only the IOMMU's: clear it whatever
	 * the status said, and count it (mtk_iommu.c:1667-1674). */
	WR(m, MMU_BLK_IOMMU, MMU_INT_CONTROL0, RD(m, MMU_BLK_IOMMU, MMU_INT_CONTROL0) | MMU_INT_CLR);
	if (!m->isr_counting || now_ms - m->isr_first_ms > MMU_ISR_WINDOW_MS) {
		m->isr_counting = 1;
		m->isr_first_ms = now_ms;
		return MMU_ISR_HANDLED;
	}
	isr_enable(m, 0);
	m->isr_pauses++;
	return MMU_ISR_PAUSED;
}

void mmu_isr_resume(struct mmu_core *m)
{
	if (m->owned && m->isr_paused)
		isr_enable(m, 1);
}

/* ---- tables ---- */

static unsigned l1_index(uint64_t iova)
{
	return (unsigned)(iova >> 20) & (MMU_L1_ENTRIES - 1);
}

static unsigned l1_span(uint64_t iova, uint64_t bytes)
{
	return (unsigned)(((iova + bytes - 1) >> 20) - (iova >> 20) + 1);
}

/* Second-level tables for every MiB of [iova, iova + bytes): all or none. */
static int attach(struct mmu_core *m, uint64_t iova, uint64_t bytes)
{
	unsigned first = l1_index(iova), n = l1_span(iova, bytes), need = 0, i, k, t = 0;

	for (i = 0; i < n; i++)
		if (!m->l2_of[first + i])
			need++;
	for (k = 0; k < m->l2_count && need; k++)
		if (!m->l2_used[k])
			need--;
	if (need)
		return MMU_E_NOMEM;
	for (i = 0; i < n; i++) {
		if (m->l2_of[first + i])
			continue;
		while (m->l2_used[t])
			t++;
		m->l2_used[t] = 1;
		for (k = 0; k < MMU_L2_ENTRIES; k++)
			m->l2[t * MMU_L2_ENTRIES + k] = 0;
		m->l2_of[first + i] = (unsigned short)(t + 1);
	}
	m->ops->sync(m->ctx);
	for (i = 0; i < n; i++)
		m->l1[first + i] = mmu_pte_table(m->l2_pa + (uint64_t)(m->l2_of[first + i] - 1) * MMU_L2_BYTES);
	m->ops->sync(m->ctx);
	return MMU_OK;
}

/* The tables of [iova, iova + bytes) out of the first level. Their
 * entries must be cleared and the range invalidated after this, before
 * detach_free. */
static void detach(struct mmu_core *m, uint64_t iova, uint64_t bytes)
{
	unsigned first = l1_index(iova), n = l1_span(iova, bytes), i;

	for (i = 0; i < n; i++)
		m->l1[first + i] = 0;
	m->ops->sync(m->ctx);
}

static void detach_free(struct mmu_core *m, uint64_t iova, uint64_t bytes)
{
	unsigned first = l1_index(iova), n = l1_span(iova, bytes), i;

	for (i = 0; i < n; i++) {
		if (m->l2_of[first + i])
			m->l2_used[m->l2_of[first + i] - 1] = 0;
		m->l2_of[first + i] = 0;
	}
}

static volatile uint32_t *pte(struct mmu_core *m, uint64_t iova)
{
	unsigned short t = m->l2_of[l1_index(iova)];

	return t ? &m->l2[(unsigned)(t - 1) * MMU_L2_ENTRIES + ((unsigned)(iova >> 12) & 0xffu)] : 0;
}

static void set_range(struct mmu_core *m, uint64_t iova, uint64_t pa, uint32_t pages)
{
	uint32_t i;

	for (i = 0; i < pages; i++)
		*pte(m, iova + (uint64_t)i * MMU_PAGE) = mmu_pte_page(pa + (uint64_t)i * MMU_PAGE);
}

static void clear_range(struct mmu_core *m, uint64_t iova, uint32_t pages)
{
	uint32_t i;

	for (i = 0; i < pages; i++) {
		volatile uint32_t *p = pte(m, iova + (uint64_t)i * MMU_PAGE);

		if (p)
			*p = 0;
	}
}

/* The effective MT6789 DT gives VDEC ports 0–11 and VDEC_FMT ports
 * 12–13 on larb4, and VENC ports 0–12 on larb7. They share the 4–8 GiB
 * domain on the multimedia IOMMU. No caller specifies a port or a bank.
 * The limits are mtk_smi_larb_mt6789_bwl's (mtk-smi.c:1104). */
static const struct {
	unsigned block, ports;
	uint8_t ostdl[MMU_CODEC_PORTS_MAX];
} codec_larb[MMU_CODEC_ENGINES] = {
	{ MMU_BLK_LARB4, MMU_CODEC_PORTS_MAX, { 0x28, 1, 0xc, 1, 1, 1, 1, 1, 1, 2, 0x18, 1, 2, 2 } },
	{ MMU_BLK_LARB7, 13, { 1, 3, 1, 1, 1, 3, 2, 0xd, 7, 5, 3, 1, 5 } },
};

int mmu_codec_faulted(const struct mmu_core *m)
{
	return AGET(&m->codec_fault) || AGET(&m->codec_stale);
}

int mmu_codec_routed(const struct mmu_core *m)
{
	return m->routed[MMU_CODEC_VDEC] || m->routed[MMU_CODEC_VENC];
}

void mmu_codec_recover(struct mmu_core *m)
{
	if (!m->owned || mmu_codec_routed(m) || !AGET(&m->codec_fault))
		return;
	(void)mmu_flush_all(m);
	ASET(&m->codec_fault, 0);
}

#define CODEC_ROUTE_MASK (LARB_MMU_EN | LARB_BANK_MASK)
#define CODEC_ROUTE (LARB_MMU_EN | LARB_BANK_SEL(MMU_CODEC_BANK))

static int codec_port(struct mmu_core *m, unsigned block, unsigned port)
{
	uint32_t off = LARB_PORT(port), live = RD(m, block, off);

	if (live == 0xffffffffu)
		return MMU_E_IO;
	if ((live & CODEC_ROUTE_MASK) == CODEC_ROUTE)
		return MMU_OK;
	WR(m, block, off, (live & ~CODEC_ROUTE_MASK) | CODEC_ROUTE);
	live = RD(m, block, off);
	return live != 0xffffffffu && (live & CODEC_ROUTE_MASK) == CODEC_ROUTE ? MMU_OK : MMU_E_IO;
}

int mmu_codec_route(struct mmu_core *m, enum mmu_codec_engine engine, int enable)
{
	if ((unsigned)engine >= MMU_CODEC_ENGINES)
		return MMU_E_RANGE;
	const unsigned block = codec_larb[engine].block, count = codec_larb[engine].ports;

	if (!enable) {
		m->routed[engine] = 0;
		return MMU_OK;
	}
	if (!m->owned || mmu_codec_faulted(m))
		return MMU_E_STATE;
	if (m->routed[engine])
		return MMU_E_BUSY;
	m->routed[engine] = 1;
	for (unsigned port = 0; port < count; port++)
		if (codec_port(m, block, port) != MMU_OK)
			return MMU_E_IO;
	/* The rest of the stock resume, in its order (mtk-smi.c:902-942). */
	for (unsigned port = 0; port < count; port++)
		WR(m, block, LARB_OSTDL(port), codec_larb[engine].ostdl[port]);
	WR(m, block, LARB_CMD_THRT, LARB_CMD_THRT_MT6789);
	WR(m, block, LARB_SW_FLAG, 1);
	for (unsigned port = 0; port < count; port++)
		WR(m, block, LARB_PORT(port), RD(m, block, LARB_PORT(port)) | LARB_BW_THRT);
	return MMU_OK;
}

/* Caller serializes both domains under the same table lock. No page
 * number, address or port selection comes from the codec daemon here. */
static int codec_window_map(struct mmu_core *m, const uint64_t *pfn, uint32_t pages, uint64_t *address,
			    uint64_t base, uint32_t window_bytes)
{
	uint32_t i, run = 0, count;
	uint64_t va, bytes = (uint64_t)pages * MMU_PAGE;
	int r;

	if (address)
		*address = 0;
	if (!m->owned || AGET(&m->codec_stale))
		return MMU_E_STATE;
	count = window_bytes / MMU_PAGE;
	if (!pfn || !address || !pages || pages > count)
		return MMU_E_RANGE;
	for (i = 0; i < pages; ++i)
		if (pfn[i] >= MMU_PA_LIMIT / MMU_PAGE)
			return MMU_E_RANGE;
	for (i = 0; i < count; ++i) {
		volatile uint32_t *entry = pte(m, base + (uint64_t)i * MMU_PAGE);

		run = entry && *entry ? 0 : run + 1;
		if (run == pages)
			break;
	}
	if (i == count)
		return MMU_E_NOMEM;
	va = base + (uint64_t)(i + 1 - pages) * MMU_PAGE;
	r = attach(m, va, bytes);
	if (r)
		return r;
	for (i = 0; i < pages; ++i)
		*pte(m, va + (uint64_t)i * MMU_PAGE) = mmu_pte_page(pfn[i] * MMU_PAGE);
	r = mmu_flush_range(m, va, bytes);
	if (r)
		ASET(&m->codec_stale, 1);
	else
		*address = va;
	return r;
}

static int codec_window_unmap(struct mmu_core *m, uint64_t address, uint32_t pages, uint64_t base,
			      uint32_t window_bytes)
{
	uint64_t bytes = (uint64_t)pages * MMU_PAGE;
	int r;

	if (!m->owned || AGET(&m->codec_stale))
		return MMU_E_STATE;
	if (!pages || bytes > window_bytes || (address & (MMU_PAGE - 1)) || address < base ||
	    address - base > window_bytes - bytes)
		return MMU_E_RANGE;
	for (uint32_t i = 0; i < pages; ++i) {
		volatile uint32_t *entry = pte(m, address + (uint64_t)i * MMU_PAGE);

		if (!entry || !*entry)
			return MMU_E_RANGE;
	}
	clear_range(m, address, pages);
	r = mmu_flush_range(m, address, bytes);
	if (r)
		ASET(&m->codec_stale, 1);
	return r;
}

int mmu_codec_map(struct mmu_core *m, const uint64_t *pfn, uint32_t pages, uint64_t *address)
{
	return codec_window_map(m, pfn, pages, address, MMU_CODEC_BASE, MMU_CODEC_BYTES);
}

int mmu_codec_unmap(struct mmu_core *m, uint64_t address, uint32_t pages)
{
	return codec_window_unmap(m, address, pages, MMU_CODEC_BASE, MMU_CODEC_BYTES);
}

int mmu_vdec_map(struct mmu_core *m, const uint64_t *pfn, uint32_t pages, uint64_t *address)
{
	return codec_window_map(m, pfn, pages, address, MMU_VDEC_BASE, MMU_VDEC_BYTES);
}

int mmu_vdec_unmap(struct mmu_core *m, uint64_t address, uint32_t pages)
{
	return codec_window_unmap(m, address, pages, MMU_VDEC_BASE, MMU_VDEC_BYTES);
}

/* ---- the display lease ---- */

static int disp_ok(const struct mmu_core *m, uint64_t token)
{
	return m->owned && m->disp.held && token == m->disp.token;
}

static int disp_inside(const struct mmu_core *m, uint32_t iova, uint64_t bytes)
{
	return (iova & (MMU_PAGE - 1)) == 0 && iova >= m->disp.base && bytes <= m->disp.size &&
	       (uint64_t)iova - m->disp.base <= m->disp.size - bytes;
}

int mmu_disp_acquire(struct mmu_core *m, uint64_t fb_pa, uint32_t fb_bytes, uint64_t *token, uint32_t *base,
		     uint32_t *size)
{
	uint64_t fb_start, fb_len, w;
	uint32_t pages;
	int r;

	if (!m->owned)
		return MMU_E_STATE;
	if (m->disp.held)
		return MMU_E_BUSY;
	if (!fb_bytes || (fb_pa & (MMU_PAGE - 1)) || fb_pa + fb_bytes > MMU_DISP_LIMIT)
		return MMU_E_RANGE;
	fb_start = fb_pa;
	pages = (uint32_t)(((uint64_t)fb_bytes + MMU_PAGE - 1) / MMU_PAGE);
	fb_len = (uint64_t)pages * MMU_PAGE;
	/* The window: the first 256 MiB step that leaves out the framebuffer
	 * and IO address 0. */
	for (w = 0x10000000ull; w + MMU_DISP_WINDOW <= MMU_DISP_LIMIT; w += 0x10000000ull)
		if (w + MMU_DISP_WINDOW <= fb_start || w >= fb_start + fb_len)
			break;
	if (w + MMU_DISP_WINDOW > MMU_DISP_LIMIT)
		return MMU_E_RANGE;
	r = attach(m, fb_start, fb_len);
	if (r)
		return r;
	r = attach(m, w, MMU_DISP_WINDOW);
	if (r) {
		detach(m, fb_start, fb_len);
		detach_free(m, fb_start, fb_len);
		return r;
	}
	set_range(m, fb_start, fb_start, pages);
	m->ops->sync(m->ctx);
	r = mmu_flush_range(m, fb_start, fb_len);
	if (r) {
		clear_range(m, fb_start, pages);
		detach(m, w, MMU_DISP_WINDOW);
		detach(m, fb_start, fb_len);
		(void)mmu_flush_range(m, fb_start, fb_len);
		detach_free(m, w, MMU_DISP_WINDOW);
		detach_free(m, fb_start, fb_len);
		return r;
	}
	m->generation++;
	m->disp.token = (m->generation << 16) | 0xd15bu;
	m->disp.base = (uint32_t)w;
	m->disp.size = MMU_DISP_WINDOW;
	m->disp.fb_pa = fb_pa;
	m->disp.fb_bytes = fb_bytes;
	ASET(&m->disp.faults, 0);
	ASET(&m->disp.last_iova, 0);
	m->disp.maps = m->disp.unmaps = m->disp.invalidates = m->disp.timeouts = m->disp.switches = 0;
	m->disp.held = 1;
	*token = m->disp.token;
	*base = m->disp.base;
	*size = m->disp.size;
	return MMU_OK;
}

int mmu_disp_map(struct mmu_core *m, uint64_t token, uint32_t iova, const uint64_t *pfn, uint32_t pages)
{
	uint32_t i;

	if (!disp_ok(m, token))
		return MMU_E_STATE;
	if (!pages || !pfn || !disp_inside(m, iova, (uint64_t)pages * MMU_PAGE))
		return MMU_E_RANGE;
	/* All or nothing: every address is checked before an entry is written. */
	for (i = 0; i < pages; i++)
		if (pfn[i] >= MMU_PA_LIMIT / MMU_PAGE)
			return MMU_E_RANGE;
	for (i = 0; i < pages; i++)
		*pte(m, (uint64_t)iova + (uint64_t)i * MMU_PAGE) = mmu_pte_page(pfn[i] * MMU_PAGE);
	m->ops->sync(m->ctx);
	m->disp.maps++;
	return MMU_OK;
}

void mmu_disp_unmap(struct mmu_core *m, uint64_t token, uint32_t iova, uint32_t pages)
{
	if (!disp_ok(m, token) || !pages || !disp_inside(m, iova, (uint64_t)pages * MMU_PAGE))
		return;
	clear_range(m, iova, pages);
	m->ops->sync(m->ctx);
	m->disp.unmaps++;
}

int mmu_disp_invalidate(struct mmu_core *m, uint64_t token, uint32_t iova, uint32_t bytes)
{
	int r;

	if (!disp_ok(m, token))
		return MMU_E_STATE;
	if (!bytes || iova < m->disp.base || (uint64_t)iova - m->disp.base + bytes > m->disp.size)
		return MMU_E_RANGE;
	r = mmu_flush_range(m, iova, bytes);
	m->disp.invalidates++;
	if (r)
		m->disp.timeouts++;
	return r;
}

/* Register writes only, at any IRQL up to the display's interrupt. */
int mmu_disp_ports(struct mmu_core *m, uint64_t token, uint32_t ovl, int translate)
{
	if (!disp_ok(m, token))
		return MMU_E_STATE;
	if (ovl >= MMU_DISP_OVLS)
		return MMU_E_RANGE;
	if (translate && !running(m))
		return MMU_E_LOST;
	if (translate)
		AOR(&m->disp.ports, 1u << ovl);
	else
		AAND(&m->disp.ports, ~(1u << ovl));
	apply_ovl(m, ovl);
	m->disp.switches++;
	return MMU_OK;
}

uint32_t mmu_disp_faults(struct mmu_core *m, uint64_t token, uint32_t *last_iova)
{
	if (!disp_ok(m, token)) {
		if (last_iova)
			*last_iova = 0;
		return 0;
	}
	if (last_iova)
		*last_iova = (uint32_t)AGET(&m->disp.last_iova);
	return (uint32_t)AGET(&m->disp.faults);
}

void mmu_disp_release(struct mmu_core *m, uint64_t token)
{
	uint64_t fb_len;
	uint32_t o, pages;

	if (!disp_ok(m, token))
		return;
	/* The ports first: from here OVL reads physical addresses, which for
	 * the framebuffer are the same. */
	for (o = 0; o < MMU_DISP_OVLS; o++)
		if ((AGET(&m->disp.ports) >> o) & 1) {
			AAND(&m->disp.ports, ~(1u << o));
			apply_ovl(m, o);
		}
	pages = (uint32_t)(((uint64_t)m->disp.fb_bytes + MMU_PAGE - 1) / MMU_PAGE);
	fb_len = (uint64_t)pages * MMU_PAGE;
	/* Out of the first level, the window's and the framebuffer's entries
	 * are unreachable; a table is cleared when it is next attached. */
	detach(m, m->disp.base, m->disp.size);
	detach(m, m->disp.fb_pa, fb_len);
	if (mmu_flush_range(m, m->disp.base, m->disp.size) || mmu_flush_range(m, m->disp.fb_pa, fb_len))
		(void)mmu_flush_all(m);
	detach_free(m, m->disp.base, m->disp.size);
	detach_free(m, m->disp.fb_pa, fb_len);
	m->disp.held = 0;
	m->disp.token = 0;
}
