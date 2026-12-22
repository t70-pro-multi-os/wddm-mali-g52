// SPDX-License-Identifier: GPL-2.0
/*
 * mtkvcu's IOMMU part (drivers/mtkvcu/mmu_core.c) against a model of the
 * MT6789 multimedia IOMMU and its larbs: a register file with the
 * invalidation and interrupt side effects, a table walker that reads the
 * tables as the hardware does (MediaTek's 34-bit short-descriptor format,
 * physical address bits 34:32 in the extra entry bits), and a TLB that
 * keeps what it walked until it is invalidated. The display lease is
 * checked against docs/MT6789-DISPLAY.md, "The IOMMU lease".
 *
 * Also the checks on VCU0's DVIN answer (vcu_devinfo.h) that mtkvcu and
 * vcuhost share, and vcuhost's IOCTL_MTKVCU_DEVINFO client
 * (vcodec/host/vcu_driver.c) against mtkvcu's answer to it, through the
 * I/O manager's METHOD_BUFFERED copies.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mmu_core.h"
#include "vcu_devinfo.h"
#include "mtkvcu_ioctl.h"
#include "vcu_driver.h"

static int failures;
#define CHECK(c)                                                                 \
	do {                                                                     \
		if (!(c)) {                                                      \
			fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
			failures++;                                              \
		}                                                                \
	} while (0)

/* ---- the model ---- */

#define L1_PA 0x41000000ull
#define L2_PA 0x42000000ull
#define PROT_PA 0x1fff0000ull
#define L2_COUNT 256u
#define TLB_SIZE 4096u

static uint32_t *l1_mem, *l2_mem;
static unsigned short l2_of[MMU_L1_ENTRIES];
static uint8_t l2_used[L2_COUNT];
static uint32_t regs[MMU_BLKS][0x400];
static unsigned writes, inval_all, inval_range, stall_polls, syncs;
static unsigned stuck_block, stuck_offset;
static int pt_stuck;		/* PT_BASE keeps what it has */
static uint32_t pt_low;		/* bits it reads back below the table's address */
static uint32_t last_wr_off[64];
static unsigned last_wr_n;

struct tlb_entry {
	int valid;
	uint64_t iova, pa;
};
static struct tlb_entry tlb[TLB_SIZE];

static void tlb_drop(uint64_t start, uint64_t end)
{
	for (unsigned i = 0; i < TLB_SIZE; i++)
		if (tlb[i].valid && tlb[i].iova >= start && tlb[i].iova <= end)
			tlb[i].valid = 0;
}

static uint32_t m_rd(void *ctx, unsigned blk, uint32_t off)
{
	(void)ctx;
	return regs[blk][off / 4];
}

static uint64_t tlb_iova(uint32_t v)
{
	return (v & 0xfffff000u) | ((uint64_t)(v & 3u) << 32);
}

static void m_wr(void *ctx, unsigned blk, uint32_t off, uint32_t val)
{
	(void)ctx;
	writes++;
	if (stuck_offset && blk == stuck_block && off == stuck_offset)
		return;
	if (blk == MMU_BLK_IOMMU && off == MMU_PT_BASE) {
		if (pt_stuck)
			return;
		val |= pt_low;
	}
	if (blk == MMU_BLK_IOMMU && last_wr_n < 64)
		last_wr_off[last_wr_n++] = off;
	if (blk == MMU_BLK_IOMMU && off == MMU_INVALIDATE) {
		if (val & MMU_INV_ALL) {
			inval_all++;
			tlb_drop(0, ~0ull);
		}
		if (val & MMU_INV_RANGE) {
			inval_range++;
			tlb_drop(tlb_iova(regs[blk][MMU_INVLD_START / 4]),
				 tlb_iova(regs[blk][MMU_INVLD_END / 4]) | 0xfffu);
			if (!stall_polls)
				regs[blk][MMU_CPE_DONE / 4] = 1;
		}
		return;
	}
	if (blk == MMU_BLK_IOMMU && off == MMU_INT_CONTROL0 && (val & MMU_INT_CLR)) {
		regs[blk][MMU_FAULT_ST0 / 4] = 0;
		regs[blk][MMU_FAULT_ST1 / 4] = 0;
		val &= ~MMU_INT_CLR;
	}
	regs[blk][off / 4] = val;
}

static void m_sync(void *ctx)
{
	(void)ctx;
	syncs++;
}

static void m_udelay(void *ctx, unsigned us)
{
	(void)ctx;
	(void)us;
	if (stall_polls && --stall_polls == 0)
		regs[MMU_BLK_IOMMU][MMU_CPE_DONE / 4] = 1;
}

static const struct mmu_ops ops = { m_rd, m_wr, m_sync, m_udelay };

static uint32_t *phys(uint64_t pa)
{
	if (pa >= L1_PA && pa < L1_PA + MMU_L1_BYTES)
		return l1_mem + (pa - L1_PA) / 4;
	if (pa >= L2_PA && pa < L2_PA + (uint64_t)L2_COUNT * MMU_L2_BYTES)
		return l2_mem + (pa - L2_PA) / 4;
	return NULL;
}

static uint64_t ext_pa(uint32_t e, uint32_t mask)
{
	return (e & mask) | ((e >> 9) & 1ull) << 32 | ((e >> 4) & 1ull) << 33 | ((e >> 5) & 1ull) << 34;
}

/* The walker: the physical address for iova, or ~0 for a fault. */
static uint64_t walk(uint64_t iova)
{
	uint32_t base = regs[MMU_BLK_IOMMU][MMU_PT_BASE / 4] & ~(MMU_L1_BYTES - 1), e1, e2;
	uint32_t *t1, *t2;

	if (!base)
		return ~0ull;
	t1 = phys(base);
	if (!t1)
		return ~0ull;
	e1 = t1[(iova >> 20) & 0x3fff];
	if ((e1 & 3u) != 1u || !(e1 & 8u))
		return ~0ull;
	t2 = phys(ext_pa(e1, 0xfffffc00u));
	if (!t2)
		return ~0ull;
	e2 = t2[(iova >> 12) & 0xff];
	if (!(e2 & 2u) || (e2 & 0xdc2u) != 0xc42u)
		return ~0ull;
	return ext_pa(e2, 0xfffff000u) | (iova & 0xfff);
}

/* A larb port reading through the TLB. */
static uint64_t xlate(uint64_t iova)
{
	unsigned h = (unsigned)((iova >> 12) % TLB_SIZE);

	if (tlb[h].valid && tlb[h].iova == (iova & ~0xfffull))
		return tlb[h].pa | (iova & 0xfff);
	{
		uint64_t pa = walk(iova);

		if (pa != ~0ull) {
			tlb[h].valid = 1;
			tlb[h].iova = iova & ~0xfffull;
			tlb[h].pa = pa & ~0xfffull;
		}
		return pa;
	}
}

static struct mmu_core M;

static void reset_model(void)
{
	memset(regs, 0, sizeof(regs));
	memset(tlb, 0, sizeof(tlb));
	writes = inval_all = inval_range = stall_polls = syncs = last_wr_n = 0;
	pt_stuck = 0;
	pt_low = 0;
	/* What the firmware leaves: bits other than MMU_EN set on the ports,
	 * register defaults in the IOMMU. */
	regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] = 0x2;
	regs[MMU_BLK_LARB0][LARB_PORT(2) / 4] = 0x2;
	regs[MMU_BLK_LARB0][LARB_PORT(3) / 4] = 0x1;	/* not a lease port */
	regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] = 0x0;
	regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] = 0x8;
	regs[MMU_BLK_IOMMU][MMU_CTRL / 4] = 0x1;
	regs[MMU_BLK_IOMMU][MMU_MISC_CTRL / 4] = 0x000a000a;
	regs[MMU_BLK_IOMMU][MMU_WR_LEN_CTRL / 4] = 0x00200020;
	regs[MMU_BLK_IOMMU][MMU_DCM_DIS / 4] = 0x3;
	mmu_core_init(&M, &ops, NULL, l1_mem, L1_PA, l2_mem, L2_PA, L2_COUNT, l2_of, l2_used, PROT_PA);
}

static unsigned l2_in_use(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < L2_COUNT; i++)
		n += l2_used[i];
	return n;
}

#define FB_PA 0x7e000000ull
#define FB_BYTES 12544000u	/* 2240 x 1400 x 4 */
#define FB_PAGES ((FB_BYTES + 4095u) / 4096u)

/* ---- the checks ---- */

static void test_snapshot_and_verdict(void)
{
	struct mmu_boot b;

	reset_model();
	mmu_snapshot(&M, &b);
	CHECK(writes == 0);
	CHECK(b.pt_base == 0 && b.port[0] == 0x2 && b.port[3] == 0x8);
	CHECK(mmu_verdict(&b) == MMU_VERDICT_OWN);

	/* A table with a translating display port is left alone. */
	regs[MMU_BLK_IOMMU][MMU_PT_BASE / 4] = 0x40000000;
	regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] |= LARB_MMU_EN;
	mmu_snapshot(&M, &b);
	CHECK(mmu_verdict(&b) == MMU_VERDICT_RUNNING);
	writes = 0;
	CHECK(mmu_take(&M, &b) == MMU_E_BUSY);
	CHECK(writes == 0 && !M.owned);

	/* A table no port uses is replaced. */
	regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] &= ~LARB_MMU_EN;
	mmu_snapshot(&M, &b);
	CHECK(mmu_verdict(&b) == MMU_VERDICT_OWN);
}

static void take(void)
{
	struct mmu_boot b;

	reset_model();
	mmu_snapshot(&M, &b);
	CHECK(mmu_take(&M, &b) == MMU_OK);
}

static void test_take(void)
{
	uint32_t *r = regs[MMU_BLK_IOMMU];
	unsigned i, pt = 99, inv = 99;

	take();
	CHECK(M.owned);
	CHECK(r[MMU_CTRL / 4] == (0x1u | MMU_CTRL_MON_EN | MMU_CTRL_TF_PROT_TO_PROGRAM));
	CHECK(r[MMU_DCM_DIS / 4] == 0);
	CHECK(r[MMU_WR_LEN_CTRL / 4] == 0);
	CHECK(r[MMU_MISC_CTRL / 4] == 0);
	CHECK(r[MMU_INT_CONTROL0 / 4] == MMU_INT_CONTROL0_EN);
	CHECK(r[MMU_INT_MAIN_CONTROL / 4] == MMU_INT_MAIN_EN);
	CHECK(r[MMU_IVRP_PADDR / 4] == (uint32_t)PROT_PA);
	CHECK(r[MMU_PT_BASE / 4] == L1_PA);
	CHECK(mmu_ttbr(L1_PA) == L1_PA);
	for (i = 0; i < last_wr_n; i++) {
		if (last_wr_off[i] == MMU_PT_BASE)
			pt = i;
		if (last_wr_off[i] == MMU_INVALIDATE)
			inv = i;
	}
	CHECK(pt < inv && inv != 99 && inval_all == 1);
	/* Nothing is entered, and no port changed. */
	CHECK(walk(0) == ~0ull && walk(FB_PA) == ~0ull);
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] == 0x2 && regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] == 0x8);
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(3) / 4] == 0x1);
	CHECK(M.pt_live == L1_PA);
}

/* The tablet's PT_BASE read 0x4 with no table: bits below the table's
 * 64 KiB are the IOMMU's. One that does not take the table is not ours. */
static void test_take_read_back(void)
{
	uint32_t *r = regs[MMU_BLK_IOMMU];
	struct mmu_boot b;

	reset_model();
	pt_low = 0x4;
	r[MMU_PT_BASE / 4] = 0x4;
	mmu_snapshot(&M, &b);
	CHECK(mmu_take(&M, &b) == MMU_OK && M.owned && M.pt_live == (L1_PA | 0x4));
	writes = 0;
	CHECK(mmu_restore(&M) == MMU_OK && inval_all == 1);	/* still running */

	/* What it read instead stays for the record. */
	reset_model();
	pt_stuck = 1;
	r[MMU_PT_BASE / 4] = 0x4;
	mmu_snapshot(&M, &b);
	CHECK(mmu_take(&M, &b) == MMU_E_IO && !M.owned && M.pt_live == 0x4);
	CHECK(r[MMU_INT_CONTROL0 / 4] == 0 && r[MMU_INT_MAIN_CONTROL / 4] == 0);
	CHECK(mmu_isr(&M, 0) == MMU_ISR_NONE);
}

static void test_table_address_range(void)
{
	struct mmu_boot b;

	reset_model();
	mmu_snapshot(&M, &b);
	M.l1_pa = MMU_TABLE_PA_LIMIT;
	CHECK(mmu_take(&M, &b) == MMU_E_RANGE && !M.owned && writes == 0);
	M.l1_pa = L1_PA;
	M.l2_pa = MMU_TABLE_PA_LIMIT - MMU_L2_BYTES;
	CHECK(mmu_take(&M, &b) == MMU_E_RANGE && !M.owned && writes == 0);
	M.l2_pa = L2_PA;
	M.prot_pa = MMU_TABLE_PA_LIMIT;
	CHECK(mmu_take(&M, &b) == MMU_E_RANGE && !M.owned && writes == 0);
}

static void test_encodings(void)
{
	CHECK(mmu_pte_page(0x7e001000ull) == (0x7e001000u | 0xc42u));
	CHECK(mmu_pte_page(0x17e001000ull) == (0x7e001000u | 0xc42u | 0x200u));
	CHECK(mmu_pte_page(0x27e001000ull) == (0x7e001000u | 0xc42u | 0x10u));
	CHECK(mmu_pte_page(0x47e001000ull) == (0x7e001000u | 0xc42u | 0x20u));
	CHECK(mmu_pte_table(L2_PA + MMU_L2_BYTES) == (L2_PA | MMU_L2_BYTES | 0x9u));
	CHECK(mmu_ttbr(0x40000000ull) == 0x40000000u);
}

static uint64_t token;
static uint32_t wbase, wsize;

static void acquire(void)
{
	take();
	CHECK(mmu_disp_acquire(&M, FB_PA, FB_BYTES, &token, &wbase, &wsize) == MMU_OK);
}

static void test_acquire(void)
{
	uint64_t t2;
	uint32_t b2, s2, i;

	take();
	/* Stale translations of the framebuffer must go before Acquire returns. */
	tlb[(FB_PA >> 12) % TLB_SIZE] = (struct tlb_entry){ 1, FB_PA, 0x12345000ull };
	writes = 0;
	CHECK(mmu_disp_acquire(&M, FB_PA, FB_BYTES, &token, &wbase, &wsize) == MMU_OK);
	CHECK(token != 0);
	CHECK((wbase & (MMU_DISP_ALIGN - 1)) == 0 && wbase != 0);
	CHECK((uint64_t)wbase + wsize <= MMU_DISP_LIMIT);
	CHECK(wsize >= 60u << 20 && wsize == MMU_DISP_WINDOW);
	CHECK(wbase + wsize <= FB_PA || wbase >= FB_PA + FB_BYTES);
	for (i = 0; i < FB_PAGES; i++)
		CHECK(xlate(FB_PA + (uint64_t)i * 4096) == FB_PA + (uint64_t)i * 4096);
	CHECK(walk(FB_PA + (uint64_t)FB_PAGES * 4096) == ~0ull);
	CHECK(walk(wbase) == ~0ull && walk(wbase + wsize - 4096) == ~0ull);
	/* The ports are left as they are. */
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] == 0x2 && regs[MMU_BLK_LARB0][LARB_PORT(2) / 4] == 0x2);
	CHECK(regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] == 0x0 && regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] == 0x8);
	/* One lease at a time. */
	CHECK(mmu_disp_acquire(&M, FB_PA, FB_BYTES, &t2, &b2, &s2) == MMU_E_BUSY);
	/* A framebuffer the window cannot avoid, or one above 4 GiB, is refused. */
	mmu_disp_release(&M, token);
	CHECK(mmu_disp_acquire(&M, 0x100000000ull, 4096, &t2, &b2, &s2) == MMU_E_RANGE);
	CHECK(mmu_disp_acquire(&M, FB_PA + 1, FB_BYTES, &t2, &b2, &s2) == MMU_E_RANGE);
	/* A framebuffer where the first window would be: the window moves. */
	CHECK(mmu_disp_acquire(&M, 0x10000000ull, FB_BYTES, &t2, &b2, &s2) == MMU_OK);
	CHECK(b2 >= 0x10000000u + FB_BYTES);
	mmu_disp_release(&M, t2);
	CHECK(l2_in_use() == 0);
	/* Not owned: nothing to lease. */
	reset_model();
	CHECK(mmu_disp_acquire(&M, FB_PA, FB_BYTES, &t2, &b2, &s2) == MMU_E_STATE);
}

/* The window the display gets, wherever the framebuffer is: what its
 * MtiInit asks of a window (docs/MT6789-DISPLAY.md, "The IOMMU lease"):
 * 64 KiB aligned, below 4 GiB, clear of the framebuffer, and room for the
 * back buffers and two primaries in framebuffer-sized slots. */
static void test_placements(void)
{
	static const uint32_t sizes[] = { FB_BYTES, 3840u * 2160u * 4u, 4096u };
	uint64_t fb, t;
	uint32_t b, w, k, pages, slot;

	take();
	for (k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
		pages = (sizes[k] + 4095u) / 4096u;
		slot = (sizes[k] + MMU_DISP_ALIGN - 1) & ~(MMU_DISP_ALIGN - 1);
		for (fb = 0; fb + sizes[k] <= MMU_DISP_LIMIT; fb += 0x2345000ull) {
			CHECK(mmu_disp_acquire(&M, fb, sizes[k], &t, &b, &w) == MMU_OK);
			CHECK((b & (MMU_DISP_ALIGN - 1)) == 0 && b != 0);
			CHECK((uint64_t)b + w <= MMU_DISP_LIMIT);
			CHECK((uint64_t)b + w <= fb || b >= fb + (uint64_t)pages * 4096);
			CHECK(w / slot >= 2 + 2);
			CHECK(walk(fb) == fb && walk(fb + (uint64_t)(pages - 1) * 4096) == fb + (uint64_t)(pages - 1) * 4096);
			mmu_disp_release(&M, t);
			CHECK(l2_in_use() == 0);
		}
	}
}

static void test_map(void)
{
	uint64_t pfn[8];
	unsigned before, i;
	static uint32_t saved[L2_COUNT * MMU_L2_ENTRIES];

	acquire();
	for (i = 0; i < 8; i++)
		pfn[i] = (0x180000000ull >> 12) + 7 * i;	/* above 4 GiB, scattered */
	/* Outside the window, or crossing its end: refused, nothing written. */
	memcpy(saved, l2_mem, sizeof(saved));
	CHECK(mmu_disp_map(&M, token, wbase - 4096, pfn, 1) == MMU_E_RANGE);
	CHECK(mmu_disp_map(&M, token, wbase + wsize - 4096, pfn, 2) == MMU_E_RANGE);
	CHECK(mmu_disp_map(&M, token, wbase + 1, pfn, 1) == MMU_E_RANGE);
	CHECK(mmu_disp_map(&M, token + 1, wbase, pfn, 1) == MMU_E_STATE);
	/* All or nothing: a bad address in the middle leaves no entry. */
	pfn[5] = MMU_PA_LIMIT / 4096;
	CHECK(mmu_disp_map(&M, token, wbase, pfn, 8) == MMU_E_RANGE);
	CHECK(memcmp(saved, l2_mem, sizeof(saved)) == 0);
	pfn[5] = (0x400000000ull >> 12) + 3;	/* bit 34 */
	/* Map enters and does not invalidate. */
	tlb[(wbase >> 12) % TLB_SIZE] = (struct tlb_entry){ 1, wbase, 0x55555000ull };
	before = inval_range + inval_all;
	syncs = 0;
	CHECK(mmu_disp_map(&M, token, wbase, pfn, 8) == MMU_OK);
	CHECK(inval_range + inval_all == before && syncs > 0);
	for (i = 0; i < 8; i++)
		CHECK(walk(wbase + i * 4096u + 0x10) == pfn[i] * 4096 + 0x10);
	CHECK(xlate(wbase) == 0x55555000ull);	/* stale until invalidated */
	CHECK(mmu_disp_invalidate(&M, token, wbase, 8 * 4096) == MMU_OK);
	CHECK(xlate(wbase) == pfn[0] * 4096);
	/* Unmap takes them out; after the invalidation nothing is readable. */
	mmu_disp_unmap(&M, token, wbase, 8);
	CHECK(xlate(wbase) == pfn[0] * 4096);
	CHECK(mmu_disp_invalidate(&M, token, wbase, 8 * 4096) == MMU_OK);
	for (i = 0; i < 8; i++)
		CHECK(xlate(wbase + i * 4096u) == ~0ull);
	/* The framebuffer's entries are not the window's to change. */
	CHECK(mmu_disp_invalidate(&M, token, (uint32_t)FB_PA, 4096) == MMU_E_RANGE);
	mmu_disp_unmap(&M, token, (uint32_t)FB_PA, 1);
	CHECK(walk(FB_PA) == FB_PA);
	mmu_disp_release(&M, token);
}

static void test_invalidate_timeout(void)
{
	uint64_t pfn = 0x90000;

	acquire();
	CHECK(mmu_disp_map(&M, token, wbase, &pfn, 1) == MMU_OK);
	/* Done after a few polls: complete. */
	stall_polls = 5;
	CHECK(mmu_disp_invalidate(&M, token, wbase, 4096) == MMU_OK);
	CHECK(regs[MMU_BLK_IOMMU][MMU_CPE_DONE / 4] == 0);
	/* Never done: an error, and everything is dropped. */
	stall_polls = 1000;
	inval_all = 0;
	CHECK(mmu_disp_invalidate(&M, token, wbase, 4096) == MMU_E_TIMEOUT);
	CHECK(inval_all == 1);
	stall_polls = 0;
	mmu_disp_release(&M, token);
}

/* What the stock files hand back, and the range checks on it. */
static void test_codec_address(void)
{
	const uint64_t base = MMU_VDEC_BASE + 0x40000, size = 3 * MMU_PAGE;

	CHECK(mmu_codec_address(base) == base && mmu_codec_address((uint32_t)base) == base);
	CHECK(mmu_codec_address((uint32_t)MMU_CODEC_BASE) == MMU_CODEC_BASE);
	CHECK(mmu_codec_inside(base, size, base, size) && mmu_codec_inside(base, size, base + size - 1, 1));
	CHECK(mmu_codec_inside(base, size, base + 5, 0) && mmu_codec_inside(base, size, base + size, 0));
	CHECK(!mmu_codec_inside(base, size, base + size, 1) && !mmu_codec_inside(base, size, base + 1, size));
	CHECK(!mmu_codec_inside(base, size, base - 1, 1) && !mmu_codec_inside(base, size, base - 1, 0));
	CHECK(!mmu_codec_inside(base, size, base + 1, ~0ull) && !mmu_codec_inside(base, size, ~0ull, 2));
	CHECK(!mmu_codec_inside(base, size, 0, 1));
}

static void test_codec_window(void)
{
	uint64_t pfn[259], first = 0, second = 0, retry = 0;
	uint64_t vdec_first = 0, vdec_second = 0, vdec_retry = 0;

	acquire();
	for (unsigned i = 0; i < 259; ++i)
		pfn[i] = (0x400000000ull >> 12) + 3 * i;
	CHECK(mmu_disp_map(&M, token, wbase, pfn, 1) == MMU_OK);
	first = 0xdeadbeefull;
	CHECK(mmu_codec_map(&M, pfn, 0, &first) == MMU_E_RANGE && !first);
	first = 0xdeadbeefull;
	CHECK(mmu_codec_map(&M, pfn, MMU_CODEC_BYTES / MMU_PAGE + 1, &first) == MMU_E_RANGE && !first);
	pfn[258] = MMU_PA_LIMIT / MMU_PAGE;
	first = 0xdeadbeefull;
	CHECK(mmu_codec_map(&M, pfn, 259, &first) == MMU_E_RANGE && !first);
	vdec_first = 0xdeadbeefull;
	CHECK(mmu_vdec_map(&M, pfn, 0, &vdec_first) == MMU_E_RANGE && !vdec_first);
	vdec_first = 0xdeadbeefull;
	CHECK(mmu_vdec_map(&M, pfn, MMU_VDEC_BYTES / MMU_PAGE + 1, &vdec_first) == MMU_E_RANGE && !vdec_first);
	CHECK(MMU_CODEC_BASE + MMU_CODEC_BYTES <= MMU_VDEC_BASE);
	CHECK((MMU_VDEC_BASE >> 32) == MMU_CODEC_BANK);
	CHECK(MMU_VDEC_BASE + MMU_VDEC_BYTES < ((uint64_t)MMU_CODEC_BANK + 1) << 32);
	CHECK(walk(MMU_CODEC_BASE) == ~0ull);
	pfn[258]--;
	CHECK(mmu_codec_map(&M, pfn, 259, &first) == MMU_OK && first == MMU_CODEC_BASE);
	for (unsigned i = 0; i < 259; ++i)
		CHECK(xlate(first + i * MMU_PAGE + 7) == pfn[i] * MMU_PAGE + 7);
	CHECK(mmu_codec_map(&M, pfn + 1, 4, &second) == MMU_OK && second == first + 259 * MMU_PAGE);
	CHECK(mmu_vdec_map(&M, pfn, 259, &vdec_first) == MMU_OK && vdec_first == MMU_VDEC_BASE);
	CHECK(vdec_first >= MMU_CODEC_BASE + MMU_CODEC_BYTES);
	for (unsigned i = 0; i < 259; ++i)
		CHECK(xlate(vdec_first + i * MMU_PAGE + 7) == pfn[i] * MMU_PAGE + 7);
	CHECK(mmu_vdec_map(&M, pfn + 1, 4, &vdec_second) == MMU_OK &&
	      vdec_second == vdec_first + 259 * MMU_PAGE);
	CHECK(mmu_codec_unmap(&M, wbase, 1) == MMU_E_RANGE);
	CHECK(mmu_codec_unmap(&M, first + 1, 1) == MMU_E_RANGE);
	CHECK(mmu_codec_unmap(&M, second, 5) == MMU_E_RANGE);
	CHECK(mmu_codec_unmap(&M, vdec_first, 1) == MMU_E_RANGE);
	CHECK(mmu_vdec_unmap(&M, first, 1) == MMU_E_RANGE);
	CHECK(mmu_vdec_unmap(&M, vdec_first, 0) == MMU_E_RANGE);
	CHECK(mmu_vdec_unmap(&M, MMU_VDEC_BASE + MMU_VDEC_BYTES - MMU_PAGE, 2) == MMU_E_RANGE);
	CHECK(mmu_vdec_unmap(&M, vdec_second, 5) == MMU_E_RANGE);
	CHECK(walk(second) == pfn[1] * MMU_PAGE);
	CHECK(walk(vdec_second + 3 * MMU_PAGE) == pfn[4] * MMU_PAGE);
	CHECK(mmu_codec_unmap(&M, first, 259) == MMU_OK);
	CHECK(mmu_codec_unmap(&M, first, 259) == MMU_E_RANGE);
	CHECK(walk(first) == ~0ull && walk(second) == pfn[1] * MMU_PAGE);
	CHECK(mmu_vdec_unmap(&M, vdec_first, 259) == MMU_OK);
	CHECK(mmu_vdec_unmap(&M, vdec_first, 259) == MMU_E_RANGE);
	CHECK(walk(vdec_first) == ~0ull && walk(vdec_second) == pfn[1] * MMU_PAGE);
	CHECK(mmu_codec_map(&M, pfn + 2, 3, &retry) == MMU_OK && retry == first);
	CHECK(xlate(first) == pfn[2] * MMU_PAGE);
	CHECK(mmu_vdec_map(&M, pfn + 3, 2, &vdec_retry) == MMU_OK && vdec_retry == vdec_first);
	CHECK(xlate(vdec_retry) == pfn[3] * MMU_PAGE);
	stall_polls = MMU_INV_POLLS + 1;
	CHECK(mmu_codec_unmap(&M, second, 4) == MMU_E_TIMEOUT && M.codec_stale && !M.codec_fault);
	CHECK(mmu_codec_map(&M, pfn, 1, &retry) == MMU_E_STATE);
	/* The pages may still be reachable: switching the codecs off does not help. */
	mmu_codec_recover(&M);
	CHECK(mmu_codec_faulted(&M) && mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_E_STATE);
	CHECK(walk(wbase) == pfn[0] * MMU_PAGE);
	stall_polls = 0;
	mmu_disp_release(&M, token);
	mmu_drop(&M);
	CHECK(mmu_codec_map(&M, pfn, 1, &retry) == MMU_E_STATE);
}

static void test_vdec_map_timeout(void)
{
	uint64_t pfn = 0x40000, address = 0xdeadbeefull;

	acquire();
	stall_polls = MMU_INV_POLLS + 1;
	CHECK(mmu_vdec_map(&M, &pfn, 1, &address) == MMU_E_TIMEOUT && !address);
	CHECK(mmu_codec_faulted(&M) && walk(MMU_VDEC_BASE) == pfn * MMU_PAGE);
	CHECK(mmu_vdec_unmap(&M, MMU_VDEC_BASE, 1) == MMU_E_STATE);
	address = 0xdeadbeefull;
	CHECK(mmu_vdec_map(&M, &pfn, 1, &address) == MMU_E_STATE && !address);
	stall_polls = 0;
	mmu_disp_release(&M, token);
	mmu_drop(&M);
}

/* A codec issues a 32-bit address. The larb adds the routed high bits
 * before the request reaches the shared IOMMU table. */
static uint64_t codec_xlate(unsigned block, unsigned port, uint32_t address)
{
	uint32_t word = regs[block][LARB_PORT(port) / 4];
	unsigned bank = (word >> 8) & 3u;

	if (!(word & LARB_MMU_EN))
		return address;
	CHECK((word & LARB_BANK_MASK) == LARB_BANK_SEL(bank));
	return xlate(((uint64_t)bank << 32) | address);
}

static void test_codec_routes(void)
{
	const uint32_t mask = LARB_MMU_EN | LARB_BANK_MASK;
	const uint32_t cfg = 0x00400008u | LARB_BANK_SEL(2);
	const uint32_t routed = (cfg & ~mask) | LARB_BANK_SEL(1) | LARB_MMU_EN;
	uint64_t pfn = 0x176543, iova = 0;
	uint32_t *d = regs[MMU_BLK_LARB4], *e = regs[MMU_BLK_LARB7];

	acquire();
	for (unsigned port = 0; port <= 14; port++) {
		d[LARB_PORT(port) / 4] = cfg;
		e[LARB_PORT(port) / 4] = cfg;
	}
	CHECK(mmu_disp_map(&M, token, wbase, &pfn, 1) == MMU_OK);
	CHECK(mmu_codec_map(&M, &pfn, 1, &iova) == MMU_OK && iova == MMU_CODEC_BASE);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_OK);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_E_BUSY);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VENC, 1) == MMU_OK);
	for (unsigned port = 0; port < 14; port++) {
		CHECK(d[LARB_PORT(port) / 4] == routed);
		CHECK(codec_xlate(MMU_BLK_LARB4, port, (uint32_t)iova + 3) == pfn * MMU_PAGE + 3);
	}
	for (unsigned port = 0; port < 13; port++) {
		CHECK(e[LARB_PORT(port) / 4] == routed);
		CHECK(codec_xlate(MMU_BLK_LARB7, port, (uint32_t)iova) == pfn * MMU_PAGE);
	}
	CHECK(d[LARB_PORT(14) / 4] == cfg && e[LARB_PORT(13) / 4] == cfg);
	/* mtk_smi_larb_mt6789_bwl's rows for larb4 and larb7. */
	for (unsigned port = 0; port < 14; port++)
		CHECK(d[LARB_OSTDL(port) / 4] == ((const uint8_t[]){ 40, 1, 12, 1, 1, 1, 1, 1, 1, 2, 24, 1, 2, 2 })[port]);
	for (unsigned port = 0; port < 13; port++)
		CHECK(e[LARB_OSTDL(port) / 4] == ((const uint8_t[]){ 1, 3, 1, 1, 1, 3, 2, 13, 7, 5, 3, 1, 5 })[port]);
	CHECK(d[LARB_OSTDL(14) / 4] == 0 && e[LARB_OSTDL(13) / 4] == 0);
	CHECK(d[LARB_CMD_THRT / 4] == 0x370256 && e[LARB_CMD_THRT / 4] == 0x370256);
	CHECK(d[LARB_SW_FLAG / 4] == 1 && e[LARB_SW_FLAG / 4] == 1);
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] == 0x2 && regs[MMU_BLK_LARB0][LARB_OSTDL(1) / 4] == 0);
	CHECK(mmu_codec_routed(&M) && mmu_restore(&M) == MMU_E_BUSY && mmu_drop(&M) == MMU_E_BUSY);
	CHECK(walk(wbase) == pfn * MMU_PAGE);

	/* The end of a route touches no larb: the power is gone by then, and
	 * nothing puts a live port back to bypass. */
	writes = 0;
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 0) == MMU_OK && !M.routed[MMU_CODEC_VDEC]);
	CHECK(mmu_codec_routed(&M) && mmu_drop(&M) == MMU_E_BUSY);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VENC, 0) == MMU_OK && !mmu_codec_routed(&M));
	CHECK(writes == 0 && d[LARB_PORT(13) / 4] == routed && e[LARB_PORT(12) / 4] == routed);
	CHECK(mmu_codec_unmap(&M, iova, 1) == MMU_OK);
	mmu_disp_release(&M, token);
	CHECK(mmu_drop(&M) == MMU_OK);
}

static void test_codec_route_failures(void)
{
	uint32_t *d = regs[MMU_BLK_LARB4];

	/* A failure half way keeps the table until the power is off. */
	take();
	d[LARB_PORT(13) / 4] = 0xffffffffu;
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_E_IO);
	CHECK(d[LARB_PORT(13) / 4] == 0xffffffffu && mmu_codec_routed(&M));
	CHECK(mmu_drop(&M) == MMU_E_BUSY && M.owned);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 0) == MMU_OK && !mmu_codec_routed(&M));
	memset(d, 0, sizeof(regs[MMU_BLK_LARB4]));

	stuck_block = MMU_BLK_LARB4;
	stuck_offset = LARB_PORT(5);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_E_IO);
	CHECK(d[LARB_PORT(4) / 4] == (LARB_BANK_SEL(1) | LARB_MMU_EN));
	CHECK(d[LARB_PORT(6) / 4] == 0 && mmu_codec_routed(&M));
	CHECK(mmu_drop(&M) == MMU_E_BUSY && M.owned);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 0) == MMU_OK && !mmu_codec_routed(&M));
	stuck_offset = 0;
	CHECK(mmu_drop(&M) == MMU_OK);
}

static void test_ports(void)
{
	uint32_t *l0 = regs[MMU_BLK_LARB0], *l1 = regs[MMU_BLK_LARB1];

	acquire();
	CHECK(mmu_disp_ports(&M, token, 0, 1) == MMU_OK);
	CHECK(l0[LARB_PORT(1) / 4] == (0x2u | LARB_MMU_EN) && l0[LARB_PORT(2) / 4] == (0x2u | LARB_MMU_EN));
	CHECK(l1[LARB_PORT(0) / 4] == 0x0 && l1[LARB_PORT(1) / 4] == 0x8);
	CHECK(l0[LARB_PORT(3) / 4] == 0x1 && l0[LARB_PORT(0) / 4] == 0);
	CHECK(mmu_disp_ports(&M, token, 0, 1) == MMU_OK);	/* idempotent */
	CHECK(l0[LARB_PORT(1) / 4] == (0x2u | LARB_MMU_EN));
	CHECK(mmu_disp_ports(&M, token, 1, 1) == MMU_OK);
	CHECK(l1[LARB_PORT(0) / 4] == LARB_MMU_EN && l1[LARB_PORT(1) / 4] == (0x8u | LARB_MMU_EN));
	CHECK((l1[LARB_PORT(1) / 4] & LARB_BANK_MASK) == 0);
	CHECK(mmu_disp_ports(&M, token, 0, 0) == MMU_OK);
	CHECK(l0[LARB_PORT(1) / 4] == 0x2 && l0[LARB_PORT(2) / 4] == 0x2);
	CHECK(mmu_disp_ports(&M, token, 2, 1) == MMU_E_RANGE);
	CHECK(mmu_disp_ports(&M, token ^ 1, 1, 0) == MMU_E_STATE);
	CHECK(l1[LARB_PORT(0) / 4] == LARB_MMU_EN);
	/* Release puts the translating ones back to bypass. */
	mmu_disp_release(&M, token);
	CHECK(l1[LARB_PORT(0) / 4] == 0x0 && l1[LARB_PORT(1) / 4] == 0x8);
	CHECK(mmu_disp_ports(&M, token, 1, 1) == MMU_E_STATE);
}

static void test_faults(void)
{
	uint32_t *r = regs[MMU_BLK_IOMMU], last = 0, pt, p1;
	uint64_t pfn = 0x55555, iova = 0;

	acquire();
	CHECK(mmu_disp_ports(&M, token, 1, 1) == MMU_OK);
	pt = r[MMU_PT_BASE / 4];
	p1 = regs[MMU_BLK_LARB1][LARB_PORT(1) / 4];
	/* The line is only the IOMMU's: cleared whatever the status says. */
	writes = 0;
	CHECK(mmu_isr(&M, 5000) == MMU_ISR_HANDLED && writes == 1 && M.faults == 0);
	/* A translation fault on MMU 0 in the window. */
	r[MMU_FAULT_ST1 / 4] = 1u;
	r[MMU0_FAULT_VA / 4] = (wbase + 0x3000u) | 1u;	/* layer bit */
	r[MMU0_INT_ID / 4] = 0x1234;
	writes = 0;
	CHECK(mmu_isr(&M, 10000) == MMU_ISR_HANDLED);
	CHECK(mmu_disp_faults(&M, token, &last) == 1 && last == wbase + 0x3000u);
	CHECK(r[MMU_FAULT_ST1 / 4] == 0 && r[MMU_INT_CONTROL0 / 4] == MMU_INT_CONTROL0_EN);
	CHECK(writes == 1);	/* only the clear */
	CHECK(r[MMU_PT_BASE / 4] == pt && regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] == p1);
	/* A codec fault on MMU 1 can coincide with a display fault on MMU 0. */
	CHECK(mmu_codec_route(&M, MMU_CODEC_VENC, 1) == MMU_OK);
	r[MMU_FAULT_ST1 / 4] = 1u | (1u << 7);
	r[MMU1_FAULT_VA / 4] = 0x00200000u | (1u << 9);
	CHECK(mmu_isr(&M, 20000) == MMU_ISR_HANDLED);
	CHECK(mmu_disp_faults(&M, token, &last) == 2 && M.faults == 2);
	CHECK(mmu_codec_faulted(&M) && mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_E_STATE);
	/* No new route while the faulting one is up; with every codec off the
	 * fault is over. Buffers can be mapped and freed throughout. */
	CHECK(mmu_codec_map(&M, &pfn, 1, &iova) == MMU_OK && mmu_codec_unmap(&M, iova, 1) == MMU_OK);
	inval_all = 0;
	mmu_codec_recover(&M);
	CHECK(mmu_codec_faulted(&M) && inval_all == 0);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VENC, 0) == MMU_OK);
	mmu_codec_recover(&M);
	CHECK(!mmu_codec_faulted(&M) && inval_all == 1);
	mmu_codec_recover(&M);
	CHECK(inval_all == 1);
	CHECK(mmu_codec_route(&M, MMU_CODEC_VDEC, 1) == MMU_OK && mmu_codec_route(&M, MMU_CODEC_VDEC, 0) == MMU_OK);
	CHECK(r[MMU_PT_BASE / 4] == pt && regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] == p1);
	/* Another error only. */
	r[MMU_FAULT_ST0 / 4] = 1u << 2;
	CHECK(mmu_isr(&M, 30000) == MMU_ISR_HANDLED && mmu_disp_faults(&M, token, NULL) == 2);
	CHECK(mmu_disp_faults(&M, token + 2, &last) == 0 && last == 0);
	mmu_disp_release(&M, token);
}

/* mtk_iommu_isr_record: a second interrupt within a second turns the
 * interrupts off, whoever caused it, and mtk_iommu_isr_restart turns them
 * on again. */
static void test_isr_storm(void)
{
	uint32_t *r = regs[MMU_BLK_IOMMU];

	acquire();
	r[MMU_FAULT_ST1 / 4] = 1u;
	r[MMU0_FAULT_VA / 4] = wbase + 0x5000u;
	CHECK(mmu_isr(&M, 5000) == MMU_ISR_HANDLED);
	r[MMU_FAULT_ST1 / 4] = 1u;
	CHECK(mmu_isr(&M, 6000) == MMU_ISR_PAUSED && M.isr_pauses == 1);
	CHECK(mmu_disp_faults(&M, token, NULL) == 2 && r[MMU_FAULT_ST1 / 4] == 0);
	CHECK(r[MMU_INT_CONTROL0 / 4] == 0 && r[MMU_INT_MAIN_CONTROL / 4] == 0);
	writes = 0;
	mmu_isr_resume(&M);
	CHECK(r[MMU_INT_CONTROL0 / 4] == MMU_INT_CONTROL0_EN && r[MMU_INT_MAIN_CONTROL / 4] == MMU_INT_MAIN_EN);
	CHECK(writes == 2);
	mmu_isr_resume(&M);
	CHECK(writes == 2);
	/* A new count, and one interrupt a second is not a storm. */
	CHECK(mmu_isr(&M, 16000) == MMU_ISR_HANDLED && mmu_isr(&M, 17001) == MMU_ISR_HANDLED);
	CHECK(mmu_isr(&M, 18001) == MMU_ISR_PAUSED && M.isr_pauses == 2);
	/* D0 entry starts a new count too; a dropped IOMMU stays quiet. */
	CHECK(mmu_restore(&M) == MMU_OK && r[MMU_INT_MAIN_CONTROL / 4] == MMU_INT_MAIN_EN);
	CHECK(mmu_isr(&M, 18002) == MMU_ISR_HANDLED && mmu_isr(&M, 18003) == MMU_ISR_PAUSED);
	CHECK(mmu_drop(&M) == MMU_OK);
	mmu_isr_resume(&M);
	CHECK(r[MMU_INT_CONTROL0 / 4] == 0 && r[MMU_INT_MAIN_CONTROL / 4] == 0);
}

static void test_restore(void)
{
	uint64_t pfn = 0x123456;
	uint32_t *r = regs[MMU_BLK_IOMMU];

	acquire();
	CHECK(mmu_disp_map(&M, token, wbase + 0x10000, &pfn, 1) == MMU_OK);
	CHECK(mmu_disp_invalidate(&M, token, wbase + 0x10000, 4096) == MMU_OK);
	CHECK(mmu_disp_ports(&M, token, 0, 1) == MMU_OK);
	/* DISP off and on: the registers are back at their defaults. */
	memset(regs, 0, sizeof(regs));
	regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] = 0x2;
	regs[MMU_BLK_LARB0][LARB_PORT(2) / 4] = 0x2;
	memset(tlb, 0x0, sizeof(tlb));
	CHECK(walk(FB_PA) == ~0ull);
	CHECK(mmu_restore(&M) == MMU_OK && M.losses == 1);
	CHECK(r[MMU_PT_BASE / 4] == mmu_ttbr(L1_PA));
	CHECK(r[MMU_INT_MAIN_CONTROL / 4] == MMU_INT_MAIN_EN && r[MMU_IVRP_PADDR / 4] == (uint32_t)PROT_PA);
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] == (0x2u | LARB_MMU_EN));
	CHECK(regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] == 0);
	CHECK(xlate(FB_PA + 4096) == FB_PA + 4096);
	CHECK(xlate(wbase + 0x10000) == pfn * 4096);
	/* DISP kept its power: nothing under a live scanout is rewritten. */
	last_wr_n = inval_all = 0;
	CHECK(mmu_restore(&M) == MMU_OK && inval_all == 0 && M.losses == 1);
	for (unsigned i = 0; i < last_wr_n; i++)
		CHECK(last_wr_off[i] == MMU_INT_CONTROL0 || last_wr_off[i] == MMU_INT_MAIN_CONTROL);
	CHECK(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] == (0x2u | LARB_MMU_EN));
	/* Lost again, and the display is first: bypass is always allowed, but
	 * a port never translates through an IOMMU without its table. */
	memset(regs, 0, sizeof(regs));
	writes = 0;
	CHECK(mmu_disp_ports(&M, token, 0, 1) == MMU_E_LOST && mmu_disp_ports(&M, token, 1, 1) == MMU_E_LOST);
	CHECK(writes == 0 && M.disp.ports == 1);
	CHECK(mmu_disp_ports(&M, token, 0, 0) == MMU_OK && M.disp.ports == 0);
	CHECK(!(regs[MMU_BLK_LARB0][LARB_PORT(1) / 4] & LARB_MMU_EN));
	CHECK(mmu_restore(&M) == MMU_OK && mmu_disp_ports(&M, token, 1, 1) == MMU_OK);
	CHECK(xlate(FB_PA) == FB_PA && (regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] & LARB_MMU_EN));
	/* An IOMMU that does not take the table back is reported. */
	memset(regs, 0, sizeof(regs));
	pt_stuck = 1;
	CHECK(mmu_restore(&M) == MMU_E_IO && mmu_disp_ports(&M, token, 1, 1) == MMU_E_LOST && M.losses == 3);
	CHECK(regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] == 0 && r[MMU_INT_MAIN_CONTROL / 4] == 0);
	pt_stuck = 0;
	mmu_disp_release(&M, token);
}

static void test_release_and_drop(void)
{
	uint64_t pfn[3] = { 0x80000, 0x80001, 0x80002 }, t2;
	uint32_t b2, s2, i;

	acquire();
	CHECK(mmu_disp_map(&M, token, wbase + wsize - 3 * 4096, pfn, 3) == MMU_OK);
	CHECK(mmu_disp_invalidate(&M, token, wbase + wsize - 3 * 4096, 3 * 4096) == MMU_OK);
	CHECK(xlate(wbase + wsize - 4096) == 0x80002000ull);
	CHECK(l2_in_use() > 0);
	mmu_disp_release(&M, token);
	CHECK(l2_in_use() == 0);
	CHECK(xlate(wbase + wsize - 4096) == ~0ull && xlate(FB_PA) == ~0ull);
	for (i = 0; i < MMU_L1_ENTRIES; i++)
		CHECK(l1_mem[i] == 0);
	CHECK(mmu_disp_map(&M, token, wbase, pfn, 1) == MMU_E_STATE);
	mmu_disp_release(&M, token);	/* twice: nothing */
	CHECK(mmu_disp_acquire(&M, FB_PA, FB_BYTES, &t2, &b2, &s2) == MMU_OK);
	CHECK(t2 != token && b2 == wbase && s2 == wsize);
	CHECK(mmu_disp_ports(&M, t2, 1, 1) == MMU_OK);
	mmu_drop(&M);
	CHECK(!M.owned && regs[MMU_BLK_IOMMU][MMU_PT_BASE / 4] == 0);
	CHECK(regs[MMU_BLK_LARB1][LARB_PORT(0) / 4] == 0 && regs[MMU_BLK_LARB1][LARB_PORT(1) / 4] == 0x8);
	CHECK(regs[MMU_BLK_IOMMU][MMU_INT_MAIN_CONTROL / 4] == 0);
	CHECK(mmu_isr(&M, 0) == MMU_ISR_NONE);
	CHECK(mmu_disp_map(&M, t2, b2, pfn, 1) == MMU_E_STATE);
}

/* Random maps, unmaps and invalidations of slots against a model of the
 * entries: after each invalidation the walker and the TLB agree with it,
 * and nothing outside the window and the framebuffer is ever entered. */
static uint64_t rnd_state = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state;
}

#define SLOT_BYTES 0xc00000u	/* 12 MiB, as the display's slots */
#define SLOTS 10u
#define SLOT_PAGES (SLOT_BYTES / 4096u)

static void test_random(void)
{
	static uint64_t want[SLOTS][SLOT_PAGES], pfn[SLOT_PAGES];
	static int mapped[SLOTS], dirty[SLOTS];
	unsigned step, s, i;

	acquire();
	memset(want, 0, sizeof(want));
	memset(mapped, 0, sizeof(mapped));
	memset(dirty, 0, sizeof(dirty));
	for (step = 0; step < 3000; step++) {
		uint32_t iova;

		s = (unsigned)(rnd() % SLOTS);
		iova = wbase + s * SLOT_BYTES;
		switch (rnd() % 4) {
		case 0: {
			unsigned n = 1 + (unsigned)(rnd() % SLOT_PAGES);
			int bad = rnd() % 8 == 0;

			for (i = 0; i < n; i++)
				pfn[i] = (rnd() % (MMU_PA_LIMIT / 4096 - 0x40000)) + 0x40000;
			if (bad)
				pfn[rnd() % n] = MMU_PA_LIMIT / 4096 + (rnd() & 0xffff);
			if (mmu_disp_map(&M, token, iova, pfn, n) == MMU_OK) {
				CHECK(!bad);
				for (i = 0; i < n; i++)
					want[s][i] = pfn[i] * 4096;
				mapped[s] = 1;
				dirty[s] = 1;
			} else {
				CHECK(bad);
			}
			break;
		}
		case 1:
			mmu_disp_unmap(&M, token, iova, SLOT_PAGES);
			memset(want[s], 0, sizeof(want[s]));
			mapped[s] = 0;
			dirty[s] = 1;
			break;
		default:
			CHECK(mmu_disp_invalidate(&M, token, iova, SLOT_BYTES) == MMU_OK);
			dirty[s] = 0;
			for (i = 0; i < 16; i++) {
				unsigned p = (unsigned)(rnd() % SLOT_PAGES);
				uint64_t got = xlate((uint64_t)iova + p * 4096u);

				CHECK(got == (want[s][p] ? want[s][p] : ~0ull));
			}
			break;
		}
	}
	(void)mapped;
	(void)dirty;
	for (i = 0; i < MMU_L1_ENTRIES; i++) {
		uint64_t at = (uint64_t)i << 20;
		int inside = (at >= wbase && at < (uint64_t)wbase + wsize) ||
			     (at + MMU_SECTION > FB_PA && at < FB_PA + FB_BYTES);

		CHECK(inside || l1_mem[i] == 0);
	}
	for (i = 0; i < FB_PAGES; i += 97)
		CHECK(walk(FB_PA + (uint64_t)i * 4096) == FB_PA + (uint64_t)i * 4096);
	mmu_disp_release(&M, token);
	CHECK(l2_in_use() == 0);
}

/* ---- LK's devinfo from DVIN ---- */

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* IOCTL_ACPI_EVAL_METHOD's answer with one argument of type, data and
 * length as ACPI.sys writes it: Length covers the header and the
 * argument, whose data takes at least four bytes. */
static uint32_t acpi_answer(uint8_t *out, uint16_t type, const uint8_t *data, uint16_t len)
{
	uint32_t total = VCU_ACPI_OUT_ARG_DATA + (len < 4 ? 4 : len);

	memset(out, 0, total);
	put32(out, VCU_ACPI_OUT_SIGNATURE);
	put32(out + VCU_ACPI_OUT_LENGTH, total);
	put32(out + VCU_ACPI_OUT_COUNT, 1);
	out[VCU_ACPI_OUT_ARG_TYPE] = (uint8_t)type;
	out[VCU_ACPI_OUT_ARG_TYPE + 1] = (uint8_t)(type >> 8);
	out[VCU_ACPI_OUT_ARG_LENGTH] = (uint8_t)len;
	out[VCU_ACPI_OUT_ARG_LENGTH + 1] = (uint8_t)(len >> 8);
	if (len)
		memcpy(out + VCU_ACPI_OUT_ARG_DATA, data, len);
	return total;
}

static void test_devinfo(void)
{
	static uint8_t lk[4 + 4 * 220], big[VCU_DEVINFO_MAX_BYTES + 8], out[VCU_ACPI_OUT_ARG_DATA + sizeof(big)];
	const uint8_t *data;
	uint32_t len, n, i;

	/* LK's devinfo: 220 words. */
	put32(lk, 220);
	for (i = 0; i < 220; i++)
		put32(lk + 4 + 4 * i, 0x11c10020u + 4 * i);
	CHECK(vcu_devinfo_size(lk, sizeof(lk)) == 884);
	CHECK(vcu_devinfo_le32(lk + 4 + 4 * VCU_DEVINFO_CODEC_WORD) == 0x11c1002cu);
	/* Bytes past the words are not part of it; a word short is not LK's. */
	CHECK(vcu_devinfo_size(lk, 600) == -1);
	CHECK(vcu_devinfo_size(lk, sizeof(lk) - 1) == -1);
	put32(big, 220);
	CHECK(vcu_devinfo_size(big, sizeof(big)) == 884);
	/* None, too short for the count, no words, the stock provider's limit. */
	CHECK(vcu_devinfo_size(lk, 0) == 0);
	CHECK(vcu_devinfo_size(NULL, 0) == 0);
	CHECK(vcu_devinfo_size(lk, 3) == -1);
	put32(big, 0);
	CHECK(vcu_devinfo_size(big, 4) == 4);
	put32(big, VCU_DEVINFO_MAX_WORDS);
	CHECK(vcu_devinfo_size(big, VCU_DEVINFO_MAX_BYTES) == (int32_t)VCU_DEVINFO_MAX_BYTES);
	put32(big, VCU_DEVINFO_MAX_WORDS + 1);
	CHECK(vcu_devinfo_size(big, sizeof(big)) == -1);
	put32(big, 0xffffffffu);
	CHECK(vcu_devinfo_size(big, sizeof(big)) == -1);

	/* DVIN's answer: LK's bytes, and the empty buffer of no \_SB.DVIF. */
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	CHECK(n == 900);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == 0 && data == out + 16 && len == 884);
	CHECK(vcu_devinfo_size(data, len) == 884 && !memcmp(data, lk, 884));
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, NULL, 0);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == 0 && len == 0 && vcu_devinfo_size(data, len) == 0);
	/* Not a buffer, no argument, a bad signature, a Length past what came
	 * back, data past Length, less than a header. */
	n = acpi_answer(out, 0 /* integer */, lk, 4);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1 && !data && !len);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	put32(out + VCU_ACPI_OUT_COUNT, 0);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1);
	put32(out + VCU_ACPI_OUT_COUNT, 2);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	out[0] ^= 1;
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	put32(out + VCU_ACPI_OUT_LENGTH, VCU_ACPI_OUT_ARG_DATA - 1);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	CHECK(vcu_acpi_buffer(out, n - 1, &data, &len) == -1);
	put32(out + VCU_ACPI_OUT_LENGTH, n - 1);
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == -1);
	CHECK(vcu_acpi_buffer(out, VCU_ACPI_OUT_ARG_DATA - 1, &data, &len) == -1);
	CHECK(vcu_acpi_buffer(NULL, 0, &data, &len) == -1);
	/* A buffer larger than LK's devinfo can be: the answer reads, the
	 * devinfo check refuses it. */
	memset(big, 0, sizeof(big));
	put32(big, VCU_DEVINFO_MAX_WORDS + 2);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, big, sizeof(big));
	CHECK(vcu_acpi_buffer(out, n, &data, &len) == 0 && len == sizeof(big) && vcu_devinfo_size(data, len) == -1);
}

/* The decoder's limits in LK's devinfo, as the stock QueryCapability reads
 * them: the tablet's word, each size, each codec, and no word at all. */
static void test_devinfo_limits(void)
{
	static const struct {
		uint32_t word, width, height;
	} sizes[] = {
		{ 0x40004000u, 2560, 1440 }, { 0x40u, 2560, 1440 }, { 0x80u, 1920, 1088 }, { 0xc0u, 2048, 1088 },
		{ ~0xc0u, 2560, 1440 },
	};
	uint8_t lk[4 + 4 * 4];
	uint32_t word, width, height;

	put32(lk, 4);
	for (unsigned i = 0; i < 4; i++)
		put32(lk + 4 + 4 * i, i == VCU_DEVINFO_CODEC_WORD ? 0x40004000u : ~0u);
	CHECK(vcu_devinfo_codec(lk, sizeof(lk), &word) && word == 0x40004000u);
	CHECK(!(word & (VCU_DEVINFO_NO_HEVC | VCU_DEVINFO_NO_VP9)));
	CHECK(!vcu_devinfo_codec(lk, sizeof(lk) - 1, &word) && !word);
	CHECK(!vcu_devinfo_codec(NULL, 0, &word) && !word);
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		vcu_devinfo_picture(sizes[i].word, &width, &height);
		CHECK(width == sizes[i].width && height == sizes[i].height);
	}
	CHECK(VCU_DEVINFO_NO_HEVC == 0x100u && VCU_DEVINFO_NO_VP9 == 0x400u);
}

/* mtkvcu with what it kept of DVIN (DevinfoLen, Devinfo), and whether the
 * handle is the service's. */
struct kmd {
	uint8_t kept[VCU_DEVINFO_MAX_BYTES];
	uint32_t len;
	int service;
	unsigned calls;
};

/* DeviceIoControl to mtkvcu as plat_vcu_ioctl sees it. METHOD_BUFFERED:
 * the driver writes a system buffer of the larger length, and only on
 * success does its information's worth go back to the caller; a failure
 * is the status's Win32 error, which plat_win.c makes an errno. The
 * driver's part is EvtIoInCallerContext's: the service check, then
 * WdfRequestRetrieveOutputBuffer(request, 1) when it has bytes, then
 * vcu_devinfo_answer. */
static int kmd_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len,
		     uint32_t *got)
{
	struct kmd *k = (struct kmd *)h;
	uint8_t sys[2 * VCU_DEVINFO_MAX_BYTES];
	int32_t n = 0;

	*got = 0;
	k->calls++;
	if (in_len > sizeof(sys) || out_len > sizeof(sys))
		return -22;
	memset(sys, 0xa5, sizeof(sys));
	if (in_len)
		memcpy(sys, in, in_len);
	if (!k->service)
		return -13;			/* STATUS_ACCESS_DENIED */
	if (code != IOCTL_MTKVCU_DEVINFO)
		return -22;
	if (k->len) {
		if (!out_len)
			return -28;		/* no output buffer: STATUS_BUFFER_TOO_SMALL */
		n = vcu_devinfo_answer(k->kept, k->len, sys, out_len);
		if (n < 0)
			return -28;		/* STATUS_BUFFER_TOO_SMALL */
	}
	memcpy(out, sys, (size_t)n);
	*got = (uint32_t)n;
	return 0;
}

static void test_devinfo_driver(void)
{
	static uint8_t lk[4 + 4 * 220], most[VCU_DEVINFO_MAX_BYTES], out[VCU_ACPI_OUT_ARG_DATA + 2048];
	static uint8_t buf[MTKVCU_DEVINFO_MAX], sys[VCU_DEVINFO_MAX_BYTES];
	struct kmd k;
	uint32_t i, n;

	put32(lk, 220);
	for (i = 0; i < 220; i++)
		put32(lk + 4 + 4 * i, 0x11c10020u + 4 * i);
	put32(most, VCU_DEVINFO_MAX_WORDS);
	for (i = 0; i < VCU_DEVINFO_MAX_WORDS; i++)
		put32(most + 4 + 4 * i, 0x5a000000u + i);

	/* LK's devinfo: DVIN's answer to what mtkvcu keeps to what the
	 * service reads, the same bytes, served. */
	memset(&k, 0, sizeof(k));
	k.service = 1;
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_SERVED && k.len == sizeof(lk));
	memset(buf, 0, sizeof(buf));
	CHECK(vcu_driver_devinfo(kmd_ioctl, (intptr_t)&k, buf) == (int32_t)sizeof(lk) && k.calls == 1);
	CHECK(!memcmp(buf, lk, sizeof(lk)) && vcu_devinfo_size(buf, sizeof(lk)) == (int32_t)sizeof(lk));
	CHECK(vcu_devinfo_le32(buf + 4 + 4 * VCU_DEVINFO_CODEC_WORD) == 0x11c1002cu);

	/* The most mtkvcu keeps fits what the service asks for. */
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, most, sizeof(most));
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_SERVED && k.len == VCU_DEVINFO_MAX_BYTES);
	CHECK(vcu_driver_devinfo(kmd_ioctl, (intptr_t)&k, buf) == (int32_t)VCU_DEVINFO_MAX_BYTES);
	CHECK(!memcmp(buf, most, sizeof(most)));

	/* An empty buffer (no \_SB.DVIF), bytes that are not LK's devinfo, a
	 * malformed answer: nothing kept, and the service reads none. */
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, NULL, 0);
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_NONE && k.len == 0);
	CHECK(vcu_driver_devinfo(kmd_ioctl, (intptr_t)&k, buf) == 0);
	put32(most, VCU_DEVINFO_MAX_WORDS + 1);
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, most, sizeof(most));
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_BAD && k.len == 0);
	CHECK(vcu_driver_devinfo(kmd_ioctl, (intptr_t)&k, buf) == 0);
	n = acpi_answer(out, 0 /* integer */, lk, 4);
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_BAD && k.len == 0);
	CHECK(vcu_devinfo_take(NULL, 0, k.kept, &k.len) == VCU_DEVINFO_BAD && k.len == 0);

	/* A handle that is not the service's is refused. */
	n = acpi_answer(out, VCU_ACPI_ARG_BUFFER, lk, sizeof(lk));
	CHECK(vcu_devinfo_take(out, n, k.kept, &k.len) == VCU_DEVINFO_SERVED);
	k.service = 0;
	CHECK(vcu_driver_devinfo(kmd_ioctl, (intptr_t)&k, buf) == -13);
	k.service = 1;

	/* A caller's buffer that cannot hold the bytes gets none of them. */
	memset(sys, 0x77, sizeof(sys));
	CHECK(vcu_devinfo_answer(k.kept, k.len, sys, k.len - 1) == -1 && sys[0] == 0x77);
	CHECK(vcu_devinfo_answer(k.kept, k.len, NULL, 4096) == -1);
	CHECK(vcu_devinfo_answer(k.kept, k.len, sys, k.len) == (int32_t)k.len && !memcmp(sys, lk, sizeof(lk)));
	CHECK(vcu_devinfo_answer(k.kept, 0, NULL, 0) == 0);
	CHECK(kmd_ioctl((intptr_t)&k, IOCTL_MTKVCU_DEVINFO, NULL, 0, buf, 100, &n) == -28 && n == 0);
}

int main(void)
{
	l1_mem = aligned_alloc(MMU_L1_BYTES, MMU_L1_BYTES);
	l2_mem = aligned_alloc(4096, (size_t)L2_COUNT * MMU_L2_BYTES);
	if (!l1_mem || !l2_mem)
		return 2;
	test_table_address_range();
	test_encodings();
	test_snapshot_and_verdict();
	test_take();
	test_take_read_back();
	test_acquire();
	test_placements();
	test_map();
	test_invalidate_timeout();
	test_codec_address();
	test_codec_window();
	test_vdec_map_timeout();
	test_codec_routes();
	test_codec_route_failures();
	test_ports();
	test_faults();
	test_isr_storm();
	test_restore();
	test_release_and_drop();
	test_random();
	test_devinfo();
	test_devinfo_limits();
	test_devinfo_driver();
	free(l1_mem);
	free(l2_mem);
	if (failures) {
		fprintf(stderr, "mtkvcu-host: %d failed\n", failures);
		return 1;
	}
	printf("mtkvcu-host: all passed\n");
	return 0;
}
