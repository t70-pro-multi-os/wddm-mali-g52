/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The MT6789 multimedia IOMMU (iommu@14016000) and the SMI larb port
 * switches, as MediaTek's mtk_iommu.c (mt6789_data) and mtk-smi.c program
 * them, with no operating system in it: mtkvcu.sys runs it in the kernel
 * and tests/mtkvcu-host runs it against a model of the IOMMU.
 *
 * One page table serves every domain (SHARE_PGTABLE): MediaTek's ARMv7
 * short-descriptor format with 34-bit IO addresses (a 16384-entry, 64 KiB
 * first level; 256-entry, 1 KiB second levels; physical addresses up to
 * 35 bits in the extra entry bits). A larb port picks its domain with the
 * IO address bits 33:32 it adds (BANK_SEL): 0 the display (0 to 4 GiB),
 * 1 the video codecs (4 to 8 GiB), 2 MDP and the camera.
 *
 * The display IOMMU lease (docs/MT6789-DISPLAY.md, "The IOMMU lease") is
 * the mmu_disp_* calls: a window of display IO addresses, the framebuffer
 * entered at its own address, and OVL's two ports.
 */
#ifndef MMU_CORE_H
#define MMU_CORE_H

#ifdef _KERNEL_MODE
#ifndef VCU_KERNEL_STDINT
#define VCU_KERNEL_STDINT
typedef signed __int8 int8_t;
typedef unsigned __int8 uint8_t;
typedef unsigned __int16 uint16_t;
typedef __int32 int32_t;
typedef unsigned __int32 uint32_t;
typedef __int64 int64_t;
typedef unsigned __int64 uint64_t;
#endif
#else
#include <stdint.h>
#endif

/* Results */
#define MMU_OK 0
#define MMU_E_STATE (-1)	/* not owned, no lease, or a bad token */
#define MMU_E_RANGE (-2)	/* outside the window, or a bad address */
#define MMU_E_NOMEM (-3)	/* no second-level table left */
#define MMU_E_TIMEOUT (-4)	/* an invalidation did not complete */
#define MMU_E_BUSY (-5)		/* a lease or DMA route is held */
#define MMU_E_IO (-6)		/* a register could not be read or verified */
#define MMU_E_LOST (-7)		/* the table went with DISP's power: restore it */

/* Register blocks */
enum { MMU_BLK_IOMMU, MMU_BLK_LARB0, MMU_BLK_LARB1, MMU_BLK_LARB4, MMU_BLK_LARB7, MMU_BLKS };

/* IOMMU registers (mtk_iommu.c) */
#define MMU_PT_BASE 0x000
#define MMU_INVALIDATE 0x020
#define MMU_INV_RANGE 0x1
#define MMU_INV_ALL 0x2
#define MMU_INVLD_START 0x024
#define MMU_INVLD_END 0x028
#define MMU_INV_SEL 0x02c	/* REG_MMU_INV_SEL_GEN2 */
#define MMU_MISC_CTRL 0x048
#define MMU_MISC_STD_AXI ((1u << 3) | (1u << 19))
#define MMU_MISC_IN_ORDER_WR ((1u << 1) | (1u << 17))
#define MMU_DCM_DIS 0x050
#define MMU_WR_LEN_CTRL 0x054
#define MMU_WR_THROT_DIS ((1u << 5) | (1u << 21))
#define MMU_CTRL 0x110
#define MMU_CTRL_MON_EN (1u << 1)
#define MMU_CTRL_TF_PROT_TO_PROGRAM (2u << 4)
#define MMU_IVRP_PADDR 0x114
#define MMU_INT_CONTROL0 0x120
#define MMU_INT_CONTROL0_EN 0x63u	/* L2 multi-hit, table walk, prefetch and miss FIFO errors */
#define MMU_INT_CLR (1u << 12)
#define MMU_INT_MAIN_CONTROL 0x124
#define MMU_INT_MAIN_EN 0x1fbfu	/* translation, multi-hit, invalid PA, replacement, TLB miss, miss FIFO */
#define MMU_CPE_DONE 0x12c
#define MMU_FAULT_ST0 0x130
#define MMU_FAULT_ST1 0x134
#define MMU_FAULT_ST1_TF ((1u << 0) | (1u << 7))	/* translation fault, MMU 0 or 1 */
#define MMU0_FAULT_VA 0x13c
#define MMU0_INVLD_PA 0x140
#define MMU1_FAULT_VA 0x144
#define MMU0_INT_ID 0x150
#define MMU1_INT_ID 0x154
/* mtk_iommu_isr_record: a second interrupt within a second turns the
 * interrupts off, mtk_iommu_isr_restart turns them on 10 s later. */
#define MMU_ISR_WINDOW_MS 1000u
#define MMU_ISR_PAUSE_MS 10000u

/* SMI larb: SMI_LARB_NONSEC_CON(port), and the rest of what
 * mtk_smi_larb_config_port_gen2_general writes when a larb powers up. */
#define LARB_PORT(p) (0x380 + 4 * (p))
#define LARB_MMU_EN (1u << 0)
#define LARB_BW_THRT (1u << 3)
#define LARB_BANK_SEL(b) ((((b) & 3u) << 8) | (((b) & 3u) << 10) | (((b) & 3u) << 12) | (((b) & 3u) << 14))
#define LARB_BANK_MASK LARB_BANK_SEL(3)
#define LARB_OSTDL(p) (0x200 + 4 * (p))	/* requests a port may have outstanding */
#define LARB_CMD_THRT 0x024
#define LARB_CMD_THRT_MT6789 0x370256u
#define LARB_SW_FLAG 0x040

/* Table sizes */
#define MMU_L1_ENTRIES 16384u
#define MMU_L1_BYTES (MMU_L1_ENTRIES * 4u)
#define MMU_L2_ENTRIES 256u
#define MMU_L2_BYTES (MMU_L2_ENTRIES * 4u)
#define MMU_PA_LIMIT (1ull << 35)
#define MMU_TABLE_PA_LIMIT (1ull << 32)
#define MMU_PAGE 4096u
#define MMU_SECTION 0x100000u

/* The display lease */
#define MMU_DISP_WINDOW 0x8000000u	/* 128 MiB */
#define MMU_DISP_ALIGN 0x10000u
#define MMU_DISP_LIMIT 0x100000000ull	/* OVL issues 32-bit addresses */
#define MMU_DISP_OVLS 2u		/* 0 OVL0 (larb0 ports 1, 2), 1 OVL0_2L (larb1 ports 0, 1) */

/* Polling an invalidation: 100 x 10 us, as mtk_iommu_tlb_flush_range_sync */
#define MMU_INV_POLLS 100u
#define MMU_INV_POLL_US 10u

struct mmu_ops {
	uint32_t (*rd)(void *ctx, unsigned blk, uint32_t off);
	void (*wr)(void *ctx, unsigned blk, uint32_t off, uint32_t val);
	/* Table writes before this are visible to the table walker after it. */
	void (*sync)(void *ctx);
	void (*udelay)(void *ctx, unsigned us);
};

/* What the firmware left, read before anything is written. */
struct mmu_boot {
	uint32_t pt_base, ctrl, int_control0, int_main, fault_st1, misc_ctrl;
	uint32_t port[4];	/* larb0 ports 1, 2; larb1 ports 0, 1 */
};

#define MMU_VERDICT_OWN 0	/* no table, or one no port we can see uses */
#define MMU_VERDICT_RUNNING 1	/* a table in use: left alone */

struct mmu_disp {
	int held;
	uint64_t token;
	uint32_t base, size;
	uint64_t fb_pa;
	uint32_t fb_bytes;
	volatile int32_t ports;	/* bit n: OVL n translates */
	volatile int32_t faults;
	volatile int32_t last_iova;
	uint32_t maps, unmaps, invalidates, timeouts, switches;
};

enum mmu_codec_engine { MMU_CODEC_VDEC, MMU_CODEC_VENC, MMU_CODEC_ENGINES };
#define MMU_CODEC_PORTS_MAX 14u

struct mmu_core {
	const struct mmu_ops *ops;
	void *ctx;
	/* The stock MT6789 table backing is physically contiguous below 4 GiB. */
	volatile uint32_t *l1;
	uint64_t l1_pa;
	volatile uint32_t *l2;
	uint64_t l2_pa;
	unsigned l2_count;
	unsigned short *l2_of;	/* per L1 entry: second-level table + 1, 0 none */
	uint8_t *l2_used;	/* per second-level table */
	uint64_t prot_pa;	/* where faulting accesses go (IVRP) */
	int owned;
	uint32_t pt_live;	/* PT_BASE as it read back after our table went in */
	uint32_t losses;	/* restores that found the table gone */
	volatile int32_t codec_fault;	/* no route until the codecs were off */
	volatile int32_t codec_stale;	/* an invalidation did not complete: no table changes */
	int routed[MMU_CODEC_ENGINES];	/* the codec is powered and its ports translate */
	uint64_t generation;
	uint32_t port_base[4];	/* the ports' words without MMU_EN and BANK_SEL */
	struct mmu_disp disp;
	/* every fault the ISR saw */
	uint32_t faults, last_st1, last_va, last_id;
	uint64_t isr_first_ms;
	int isr_counting, isr_paused;
	uint32_t isr_pauses;
};

/* l2_of must hold MMU_L1_ENTRIES entries, l2_used l2_count. */
void mmu_core_init(struct mmu_core *m, const struct mmu_ops *ops, void *ctx, volatile uint32_t *l1, uint64_t l1_pa,
		   volatile uint32_t *l2, uint64_t l2_pa, unsigned l2_count, unsigned short *l2_of, uint8_t *l2_used,
		   uint64_t prot_pa);
void mmu_snapshot(struct mmu_core *m, struct mmu_boot *b);
int mmu_verdict(const struct mmu_boot *b);
/* Takes the IOMMU: the empty table, the stock settings, all invalidated. */
int mmu_take(struct mmu_core *m, const struct mmu_boot *b);
/* After DISP comes back: the same settings and table if they are gone, the
 * ports as leased. */
int mmu_restore(struct mmu_core *m);
/* Gives the IOMMU back once every codec is off. */
int mmu_drop(struct mmu_core *m);
int mmu_flush_all(struct mmu_core *m);
int mmu_flush_range(struct mmu_core *m, uint64_t iova, uint64_t bytes);
/* The interrupt, at now_ms: always cleared and counted while the IOMMU is
 * owned, as the stock handler does. Never resets the IOMMU or switches a
 * port. PAUSED: its interrupts are off until mmu_isr_resume. */
enum { MMU_ISR_NONE, MMU_ISR_HANDLED, MMU_ISR_PAUSED };
int mmu_isr(struct mmu_core *m, uint64_t now_ms);
/* MMU_ISR_PAUSE_MS after a pause, with mmu_isr held off. */
void mmu_isr_resume(struct mmu_core *m);

/* The display lease (docs/MT6789-DISPLAY.md, "The IOMMU lease"). */
int mmu_disp_acquire(struct mmu_core *m, uint64_t fb_pa, uint32_t fb_bytes, uint64_t *token, uint32_t *base,
		     uint32_t *size);
int mmu_disp_map(struct mmu_core *m, uint64_t token, uint32_t iova, const uint64_t *pfn, uint32_t pages);
void mmu_disp_unmap(struct mmu_core *m, uint64_t token, uint32_t iova, uint32_t pages);
int mmu_disp_invalidate(struct mmu_core *m, uint64_t token, uint32_t iova, uint32_t bytes);
/* MMU_E_LOST: asked to translate without the table; nothing was changed. */
int mmu_disp_ports(struct mmu_core *m, uint64_t token, uint32_t ovl, int translate);
uint32_t mmu_disp_faults(struct mmu_core *m, uint64_t token, uint32_t *last_iova);
void mmu_disp_release(struct mmu_core *m, uint64_t token);

/* The stock VCU and VDEC dma-ranges select bank 1 (4 to 8 GiB).
 * Carve out 256 MiB above the low register windows: the stock daemon takes
 * 20 MiB for an H.264 decoder at 1920x1080 and 28 MiB at 2560x1440. The
 * page tables stay attached while the IOMMU is live. Only the owner passes
 * page numbers. If invalidation times out, retain the pages until teardown:
 * the codecs may still reach them, so no table changes and no route from
 * then on. */
#define MMU_CODEC_BANK 1u
#define MMU_CODEC_BASE 0x120000000ull
#define MMU_CODEC_BYTES 0x10000000u
/* Decoder frame DMA has its own 512 MiB window, still in bank 1. */
#define MMU_VDEC_BASE 0x130000000ull
#define MMU_VDEC_BYTES 0x20000000u

/* The stock files hand back the low 32 bits of an address, and the stock
 * driver adds the bank (mtk_vcu.c:2354, iommu-padding). */
static __inline uint64_t mmu_codec_address(uint64_t address)
{
	return address | (uint64_t)MMU_CODEC_BANK << 32;
}

/* All of [address, address + bytes) in the buffer [base, base + size). */
static __inline int mmu_codec_inside(uint64_t base, uint64_t size, uint64_t address, uint64_t bytes)
{
	return bytes <= size && address >= base && address - base <= size - bytes;
}

int mmu_codec_faulted(const struct mmu_core *m);
int mmu_codec_routed(const struct mmu_core *m);
/* With no route a codec's translation fault is over: everything out of the
 * TLB, and the next codec may route again. */
void mmu_codec_recover(struct mmu_core *m);
/* 1 with the codec's larb just powered up, 0 once its power is off, also
 * after a failure. The ports translate until then, as in the stock driver
 * (mtk_smi_larb_suspend, mtk-smi.c:4748): a codec whose daemon died can
 * still be at a picture, and in bypass its IO addresses would go out as
 * physical ones. */
int mmu_codec_route(struct mmu_core *m, enum mmu_codec_engine engine, int enable);
int mmu_codec_map(struct mmu_core *m, const uint64_t *pfn, uint32_t pages, uint64_t *address);
int mmu_codec_unmap(struct mmu_core *m, uint64_t address, uint32_t pages);
int mmu_vdec_map(struct mmu_core *m, const uint64_t *pfn, uint32_t pages, uint64_t *address);
int mmu_vdec_unmap(struct mmu_core *m, uint64_t address, uint32_t pages);

/* Entry encodings, for the tests. */
uint32_t mmu_pte_page(uint64_t pa);
uint32_t mmu_pte_table(uint64_t pa);
uint32_t mmu_ttbr(uint64_t pa);

#endif
