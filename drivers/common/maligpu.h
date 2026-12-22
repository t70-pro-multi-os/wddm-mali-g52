/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Mali GPU itself (G52 on the RK3576, G57 on the MT6789), shared by
 * malikm (KMDF, Panfrost uAPI) and the WDDM driver: power-up and reset, the GPU's page tables and address space, the
 * job slots and the interrupt status. No WDF, no scheduling, no objects:
 * the drivers decide who maps what and when jobs run.
 *
 * The sequences follow Linux Panfrost (panfrost_gpu.c, panfrost_mmu.c,
 * panfrost_job.c) for the G52; M1 proved the page table format and the job
 * registers on the board, M3 and M4 the rest.
 */
#pragma once
#include <ntddk.h>
#include "malimmu_calc.h"
#include "malisoc.h"

/* ---- the SoC this build is for ----
 * The mt6789 branch builds for the MediaTek MT6789 (Mali-G57 MC2, Valhall v9
 * job manager) in the Teclast T70 Pro unless MALI_SOC_RK3576 is defined, which
 * gives upstream's RK3576 (Mali-G52 MC3, Bifrost) build. The register
 * interface the drivers use is the same on both; what differs is who powers
 * the GPU, the GPU_ID it expects, the core quirks and the page-table format. */
#if defined(MALI_SOC_RK3576) && defined(MALI_SOC_MT6789)
#error "Select one Mali SoC family"
#elif !defined(MALI_SOC_RK3576) && !defined(MALI_SOC_MT6789)
#define MALI_SOC_MT6789 1
#endif

#ifdef MALI_SOC_RK3576
/* RK3576: the firmware powers PD_GPU; PMU STATUS0 bit 25 clear and ACK0 bit 0
 * clear mean the domain is on and its bus is not idle. */
#define PMU_PA                  0x27380000ULL
#define PMU_ACK0                0x120
#define PMU_STATUS0             0x230
#define MALI_GPU_ID             0x7402      /* GPU_ID >> 16: Mali-G52 */
#define MALI_GPU_NAME           L"Mali-G52"
#define MALI_GPU_ARCH           L"Mali-G52 MC3 (Bifrost)"
#define MK_PT_FORMAT            MKM_LPAE
#else
/* MT6789: the driver powers the GPU itself, through the SoC power driver's
 * MFG lease (mt6789.h, docs/MT6789-POWER.md), and says so in Powered before
 * anything here touches a register. The MMU runs the AArch64 4 KiB format. */
#define MK_PT_FORMAT            MKM_AARCH64_4K
#define MALI_GPU_ID             0x9093      /* GPU_ID >> 16: Mali-G57 (Mesa PAN_PROD_ID(9, 0, 3)) */
#define MALI_GPU_NAME           L"Mali-G57"
#define MALI_GPU_ARCH           L"Mali-G57 MC2 (Valhall)"
#endif

/* ---- registers (names and offsets as in Linux panfrost_regs.h) ---- */

#define GPU_ID                  0x000
#define GPU_L2_FEATURES         0x004
#define GPU_CORE_FEATURES       0x008
#define GPU_TILER_FEATURES      0x00C
#define GPU_MEM_FEATURES        0x010
#define GPU_MMU_FEATURES        0x014
#define GPU_AS_PRESENT          0x018
#define GPU_JS_PRESENT          0x01C
#define GPU_INT_RAWSTAT         0x020
#define GPU_INT_CLEAR           0x024
#define GPU_INT_MASK            0x028
#define GPU_INT_STAT            0x02C
#define GPU_CMD                 0x030
#define GPU_STATUS              0x034
#define GPU_FAULT_STATUS        0x03C
#define GPU_FAULT_ADDRESS_LO    0x040
#define GPU_FAULT_ADDRESS_HI    0x044
#define GPU_AFBC_FEATURES       0x04C
#define GPU_CYCLE_COUNT_LO      0x090
#define GPU_CYCLE_COUNT_HI      0x094
#define GPU_TIMESTAMP_LO        0x098
#define GPU_TIMESTAMP_HI        0x09C
#define GPU_THREAD_MAX_THREADS  0x0A0
#define GPU_THREAD_MAX_WORKGROUP_SIZE 0x0A4
#define GPU_THREAD_MAX_BARRIER_SIZE 0x0A8
#define GPU_THREAD_FEATURES     0x0AC
#define GPU_TEXTURE_FEATURES(n) (0x0B0 + (n) * 4)
#define GPU_JS_FEATURES(n)      (0x0C0 + (n) * 4)
#define GPU_SHADER_PRESENT_LO   0x100
#define GPU_SHADER_PRESENT_HI   0x104
#define GPU_TILER_PRESENT_LO    0x110
#define GPU_TILER_PRESENT_HI    0x114
#define GPU_L2_PRESENT_LO       0x120
#define GPU_L2_PRESENT_HI       0x124
#define SHADER_READY_LO         0x140
#define TILER_READY_LO          0x150
#define L2_READY_LO             0x160
#define SHADER_PWRON_LO         0x180
#define TILER_PWRON_LO          0x190
#define L2_PWRON_LO             0x1A0
#define SHADER_PWROFF_LO        0x1C0
#define TILER_PWROFF_LO         0x1D0
#define L2_PWROFF_LO            0x1E0
#define SHADER_PWRTRANS_LO      0x200
#define TILER_PWRTRANS_LO       0x210
#define L2_PWRTRANS_LO          0x220
#define GPU_COHERENCY_FEATURES  0x300
#define GPU_COHERENCY_ENABLE    0x304
#define GPU_THREAD_TLS_ALLOC    0x310
#define GPU_STACK_PRESENT_LO    0xE00
#define GPU_STACK_PRESENT_HI    0xE04
#define GPU_JM_CONFIG           0xF00
#define GPU_SHADER_CONFIG       0xF04
#define GPU_TILER_CONFIG        0xF08
#define GPU_L2_MMU_CONFIG       0xF0C

/* What the stock kbase (r54, mali_avalon/a16w_jm) sets up on a G57, tNAx in
 * its tables. SHADER_CONFIG: the varying algorithm for TTRX_2968/3162; the
 * G57 has no TLS hashing (mali_base_hwconfig_features.h). L2_MMU_CONFIG: the
 * limits of outstanding reads (bits 12:7) and writes (17:13), 0 for none
 * (mali_kbase_l2_mmu_config.c). COHERENCY_ENABLE: none, the device tree
 * names no system-coherency. */
#define SC_VAR_ALGORITHM        (1u << 29)
#define L2_MMU_CONFIG_LIMITS    0x0003FF80u
#define GPU_COHERENCY_NONE      31u

/* The shader cores of a G57 MC2, stacks 0 and 2, which MFG2 and MFG3 power:
 * gpufreq_mt6789.h GPU_SHADER_PRESENT_2, which the stock kbase takes for
 * SHADER_PRESENT where the two differ (kbase_gpuprops_init). */
#define MT6789_SHADER_CORES     0x5u

#define GPU_CMD_SOFT_RESET      0x01
#define GPU_CMD_HARD_RESET      0x02
#define GPU_CMD_CYCLE_COUNT_START 0x05    /* the cycle counter, and the system timestamp's propagation */
#define GPU_CMD_CYCLE_COUNT_STOP 0x06
#define GPU_CMD_CLEAN_INV_CACHES 0x08
#define GPU_STATUS_CYCLE_COUNT_ACTIVE (1u << 6)
#define GPU_IRQ_FAULT           (1u << 0)
#define GPU_IRQ_MULTIPLE_FAULT  (1u << 7)
#define GPU_IRQ_RESET_COMPLETED (1u << 8)
#define GPU_IRQ_CLEAN_CACHES_COMPLETED (1u << 17)

#define JM_IDVS_GROUP_SIZE_SHIFT 16
#define JM_DEFAULT_IDVS_GROUP_SIZE 0xF

#define JOB_INT_RAWSTAT         0x1000
#define JOB_INT_CLEAR           0x1004
#define JOB_INT_MASK            0x1008
#define JOB_INT_STAT            0x100C
#define JOB_INT_JS_STATE        0x1010
#define JS_BASE                 0x1800
#define JS_SLOT(n)              (JS_BASE + (n) * 0x80)
#define JS_HEAD_LO              0x00
#define JS_HEAD_HI              0x04
#define JS_TAIL_LO              0x08
#define JS_TAIL_HI              0x0C
#define JS_COMMAND              0x20
#define JS_STATUS               0x24
#define JS_HEAD_NEXT_LO         0x40
#define JS_HEAD_NEXT_HI         0x44
#define JS_AFFINITY_NEXT_LO     0x50
#define JS_AFFINITY_NEXT_HI     0x54
#define JS_CONFIG_NEXT          0x58
#define JS_COMMAND_NEXT         0x60
#define JS_COMMAND_NOP          0x00
#define JS_COMMAND_START        0x01
#define JS_COMMAND_SOFT_STOP    0x02
#define JS_COMMAND_HARD_STOP    0x03
/* Act only if the chain on the slot was started with JOB_CHAIN_FLAG 0 (or
 * 1), so a stop meant for a chain that has just finished cannot hit the
 * next one (HW_FEATURE_JOBCHAIN_DISAMBIGUATION, which the G52 has). */
#define JS_COMMAND_SOFT_STOP_0  0x04
#define JS_COMMAND_HARD_STOP_0  0x05
#define JS_COMMAND_SOFT_STOP_1  0x06
#define JS_COMMAND_HARD_STOP_1  0x07

/* JS_STATUS: the exception code of the chain the slot last ran. */
#define JS_STATUS_DONE          0x01
#define JS_STATUS_STOPPED       0x03    /* soft-stopped; resume from JS_TAIL */
#define JS_STATUS_TERMINATED    0x04    /* hard-stopped */
#define JS_STATUS_ACTIVE        0x08

#define JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE (3u << 8)
#define JS_CONFIG_JOB_CHAIN_FLAG (1u << 11)
#define JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE (3u << 12)
#define JS_CONFIG_THREAD_PRI(n) ((n) << 16)

#define MMU_INT_RAWSTAT         0x2000
#define MMU_INT_CLEAR           0x2004
#define MMU_INT_MASK            0x2008
#define MMU_INT_STAT            0x200C
#define AS0                     0x2400
#define AS_TRANSTAB_LO          0x00
#define AS_TRANSTAB_HI          0x04
#define AS_MEMATTR_LO           0x08
#define AS_MEMATTR_HI           0x0C
#define AS_LOCKADDR_LO          0x10
#define AS_LOCKADDR_HI          0x14
#define AS_COMMAND              0x18
#define AS_FAULTSTATUS          0x1C
#define AS_FAULTADDRESS_LO      0x20
#define AS_FAULTADDRESS_HI      0x24
#define AS_STATUS               0x28
#define AS_TRANSCFG_LO          0x30
#define AS_TRANSCFG_HI          0x34
#define AS_COMMAND_UPDATE       0x01
#define AS_COMMAND_LOCK         0x02
#define AS_COMMAND_FLUSH_PT     0x04
#define AS_STATUS_ACTIVE        0x01

/* ---- the GPU virtual address space, as Linux Panfrost lays it out ---- */
#define MK_VA_START             0x2000000ULL            /* 32 MB */
#define MK_VA_END               0x100000000ULL          /* 4 GB */
#define MK_VA_PAGES             ((ULONG)((MK_VA_END - MK_VA_START) >> PAGE_SHIFT))
#define MK_EXEC_WINDOW          0x1000000ULL            /* the PC is 24 bits */

/* Page table entries in this build's format (malimmu_calc.h): a table is
 * pa | 3 in both; a leaf is read/write, cached, optionally read-only and
 * no-execute. MK_PTE_XN is the leaf's no-execute bits. */
#define MK_PTE_TABLE            MKM_TABLE
#define MK_PTE_XN               (MK_PT_FORMAT == MKM_AARCH64_4K ? MKM_A64_XN : MKM_LPAE_XN)
#define MkPteLeaf(Pa, ReadOnly, NoExec) MkmLeaf(MK_PT_FORMAT, (Pa), (ReadOnly), (NoExec))

typedef struct _GPU_FEATURES {
    ULONG Id, Revision;
    ULONG64 ShaderPresent, TilerPresent, L2Present, StackPresent;
    ULONG AsPresent, JsPresent;
    ULONG L2Features, CoreFeatures, TilerFeatures, MemFeatures, MmuFeatures;
    ULONG ThreadFeatures, MaxThreads, MaxWorkgroupSize, MaxBarrierSize;
    ULONG CoherencyFeatures, AfbcFeatures, ThreadTlsAlloc, NrCoreGroups;
    ULONG TextureFeatures[4];
    ULONG JsFeatures[16];
} GPU_FEATURES;

/* Diagnostics go wherever the owning driver keeps them (the registry). */
typedef void (*MK_LOG_FN)(void *Owner, PCWSTR Name, ULONG Value);

/* The durable record of a start (docs/MT6789-RECORD.md): one entry per
 * step, at any IRQL. NULL where the driver keeps none (the RK3576). An
 * entry with MK_STEP_BEGIN is written before a step that could hang the
 * SoC, so a record that ends there names the step. */
typedef void (*MK_REC_FN)(void *Owner, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);

#define MK_STEP_BEGIN           0x8000u
#define MK_STEP_GPU_ID          0x50u   /* GPU_ID, the ID expected */
#define MK_STEP_GPU_RESET       0x51u   /* 1 soft, 2 hard, 0 neither; GPU_INT_RAWSTAT */
#define MK_STEP_GPU_PRESENT     0x52u   /* SHADER, TILER, L2, STACK present (low words) */
#define MK_STEP_GPU_FEATURES    0x53u   /* L2, CORE and MMU features; AS | JS << 16 present */
#define MK_STEP_GPU_CORES       0x54u   /* L2, SHADER and TILER ready; the one that did not come up */
#define MK_STEP_GPU_AS          0x55u   /* TRANSTAB, TRANSCFG, MEMATTR low and high words */
#define MK_STEP_GPU_CONFIG      0x56u   /* SHADER, TILER, L2_MMU and JM_CONFIG as read after the reset */
#define MK_STEP_GPU_READY       0x57u
#define MK_STEP_GPU_OFF         0x58u   /* SHADER, TILER, L2 ready after; what failed: 1 the cores, 3 an L2 clean */
#define MK_STEP_GPU_AGAIN       0x59u   /* MkGpuBringup after a fault: its result, Resets */
#define MK_STEP_GPU_FAULT       0x5Au   /* GPU_FAULT_STATUS, its address low and high, GPU_INT_STAT */
#define MK_STEP_FIRST_JOB       0x60u   /* slot, done/error bits, JS_STATUS, MMU fault status */

typedef struct _MK_GPU {
    /* The SoC (malisoc.h), set by the owning driver before MkGpuInit;
     * NULL: MkGpuInit refuses and touches nothing. */
    const MK_SOC *Soc;
    volatile ULONG *Regs;
    SIZE_T RegsLength;
    BOOLEAN Ready;              /* powered and AS0 live: registers may be touched */
    BOOLEAN AsStuck;            /* an AS0 command never ended: no more of them until a reset */
    GPU_FEATURES F;

    /* AS0's page tables: L0, one L1, up to four L2 (one per GB), L3 on demand.
     * Callers serialise map and unmap. */
    PULONG64 L0, L1, L2[4];
    PULONG64 L3[4][512];
    ULONG64 L0Pa;
    RTL_BITMAP VaMap;
    PULONG VaBits;

    /* What the ISR collected, for whoever waits on jobs. */
    volatile LONG JobIrqStatus; /* JOB_INT_STAT bits */
    volatile LONG MmuIrqStatus;
    ULONG Irqs, Resets, LastMmuFault, LastGpuFault;
    ULONG64 LastFaultAddress, LastGpuFaultAddress;

    MK_LOG_FN Log;
    void *LogOwner;
    MK_REC_FN Rec;
    void *RecOwner;
    BOOLEAN Powered;            /* MT6789: the driver has the GPU's power domains on */
    BOOLEAN JobNoted;           /* the first job since MkGpuInit is in the record */
    ULONG CycleRefs;            /* users of the cycle counter (MkCycleGet), caller-serialised */
} MK_GPU;

#define MK_RD(g, o)     READ_REGISTER_ULONG((PULONG)((PUCHAR)(g)->Regs + (o)))
#define MK_WR(g, o, v)  WRITE_REGISTER_ULONG((PULONG)((PUCHAR)(g)->Regs + (o)), (v))
#define MK_LOG(g, n, v) do { if ((g)->Log) (g)->Log((g)->LogOwner, (n), (v)); } while (0)
#define MK_REC(g, s, st, a, b, c, d) \
    do { if ((g)->Rec) (g)->Rec((g)->RecOwner, (s), (st), (a), (b), (c), (d)); } while (0)

/* Complete every store this CPU has made, to memory the GPU reads through a
 * write-combined (Normal non-cacheable) mapping, before the GPU is told. */
#define MkStoreBarrier() __dsb(_ARM64_BARRIER_SY)

/* Power-up from cold; Bringup again after a fault (reset, power, AS0, masks).
 * Both end by marking the GPU ready and then opening its interrupts. On the
 * MT6789 both sleep while the reset runs: APC_LEVEL or below. Upstream's
 * builds call Bringup at interrupt level.
 * MkGpuStop masks the interrupts and marks the GPU not ready (any IRQL);
 * MkGpuCoresOff then cleans the L2 and powers the shader cores down,
 * PASSIVE_LEVEL, before the driver takes the GPU's power domains away. */
NTSTATUS MkGpuInit(MK_GPU *Gpu);
BOOLEAN MkGpuBringup(MK_GPU *Gpu);
void MkGpuStop(MK_GPU *Gpu);
NTSTATUS MkGpuCoresOff(MK_GPU *Gpu);

/* The first job's result since MkGpuInit, into the record. Any IRQL. */
void MkGpuNoteJob(MK_GPU *Gpu, ULONG Slot, ULONG Bits);

/* Page tables and addresses. MkVaAlloc keeps executable ranges inside one
 * 16 MB window (the shader program counter is 24 bits). MkMmuReserve makes
 * the tables a range needs, after which mapping it cannot fail.
 * MkMmuDummyPages gives a range VidMm unmapped its dummy page, read/write
 * and no-execute (DxgkDdiBuildPagingBuffer, "Unmap aperture segment").
 * MkMmuStuck: the address space takes no command any more, only a reset helps
 * (panfrost_mmu.c wait_ready schedules one). */
NTSTATUS MkMmuInit(MK_GPU *Gpu);
void MkMmuFree(MK_GPU *Gpu);
BOOLEAN MkVaAlloc(MK_GPU *Gpu, ULONG Pages, BOOLEAN Exec, ULONG64 *Va);
void MkVaFree(MK_GPU *Gpu, ULONG64 Va, ULONG Pages);
BOOLEAN MkMmuReserve(MK_GPU *Gpu, ULONG64 Va, ULONG Pages);
NTSTATUS MkMmuMapPages(MK_GPU *Gpu, ULONG64 Va, const PFN_NUMBER *Pfn, ULONG Pages, BOOLEAN NoExec);
void MkMmuUnmapPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages);
void MkMmuDummyPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages, PFN_NUMBER Dummy);
#define MkMmuStuck(g)   ((g)->Ready && (g)->AsStuck)

/* Jobs: start a chain on a slot without waiting; collect its done (bit
 * slot) and error (bit 16 + slot) status, from the ISR or the raw register. */
void MkJobStart(MK_GPU *Gpu, ULONG Slot, ULONG64 Jc, BOOLEAN ChainFlag);
ULONG MkJobTakeStatus(MK_GPU *Gpu, ULONG Slot);
ULONG MkJobSlotStatus(MK_GPU *Gpu, ULONG Slot);
ULONG MkJobRawStat(MK_GPU *Gpu);       /* JOB_INT_RAWSTAT, not acknowledged */
void MkJobHardStop(MK_GPU *Gpu, ULONG Slot);

/* Soft-stop the chain on a slot if it was started with this chain flag. The
 * chain stops at a point it can be resumed from (between jobs, or between
 * tiles of a fragment job), raises the slot's error bit, and leaves
 * JS_STATUS_STOPPED with JS_HEAD = JS_TAIL = the job to resume at; starting
 * that address again continues the chain. If the chain finishes first, the
 * slot reports done and the stop does nothing. */
void MkJobSoftStop(MK_GPU *Gpu, ULONG Slot, BOOLEAN ChainFlag);
ULONG64 MkJobHead(MK_GPU *Gpu, ULONG Slot);
ULONG64 MkJobTail(MK_GPU *Gpu, ULONG Slot);

/* The GPU's cycle counter and its timestamp (GPU_CYCLE_COUNT,
 * GPU_TIMESTAMP), which a job reads for a timestamp write or the shader
 * clock. Neither moves outside CYCLE_COUNT_START..STOP. The timestamp is
 * the SoC's system counter as the GPU receives it, at the generic timer's
 * CNTFRQ_EL0, plus TIMESTAMP_OFFSET, which stays at its reset value 0 here
 * as in kbase for a job-manager GPU. Users are counted, as kbase
 * (kbase_pm_request_gpu_cycle_counter) and Linux panfrost
 * (panfrost_cycle_counter_get) count them: the first starts the counter,
 * the last stops it, a reset stops it and MkGpuBringup starts it again
 * while it has users. The caller serialises all four (maliwddm: at the
 * interrupt's level); any IRQL. MkCycleActive waits up to Us microseconds
 * for GPU_STATUS to say the counter runs. MkTimestamp reads HI, LO and HI
 * again, and once more if a carry came between. */
void MkCycleGet(MK_GPU *Gpu);
void MkCyclePut(MK_GPU *Gpu);
BOOLEAN MkCycleActive(MK_GPU *Gpu, ULONG Us);
ULONG64 MkTimestamp(MK_GPU *Gpu);

/* One handler for all three lines; claims whatever is pending. */
BOOLEAN MkIsr(MK_GPU *Gpu);
