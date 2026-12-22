/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The MT6789's display, maliwddm's side: scanout_mt6789.c, color_mt6789.c
 * and iommu_mt6789.c (docs/MT6789-DISPLAY.md has the whole, with sources),
 * and what display.c, command.c and panel_mt6789.c ask of them.
 */
#pragma once

#ifdef MALI_SOC_MT6789

#define MTS_COPY_ROW(Dst, Src, Bytes) RtlCopyMemory((Dst), (Src), (Bytes))
#include "mtscan_calc.h"
#include "mtcolor_calc.h"
#include "mtiova_calc.h"

/* ---- registers ---- */

/* MMSYS config, 0x14000000 */
#define MMSYS_CG_CON0           0x100           /* 1: the block's clock is gated */
#define MMSYS_CG_AAL0           (1u << 8)
#define MMSYS_CG_CCORR0         (1u << 9)
#define MMSYS_CG_COLOR0         (1u << 10)
#define MMSYS_CG_GAMMA0         (1u << 13)
#define MMSYS_CG_POSTMASK0      (1u << 14)
#define MMSYS_CG_DITHER0        (1u << 16)
#define MMSYS_CG_COLOR_PATH     0x16700u        /* the six colour blocks */
#define MMSYS_RDMA0_SOUT        0xF0C           /* 0 to DSI0's input, 1 to COLOR0 */
#define MMSYS_DITHER0_MOUT      0xF20           /* bit 0 to DSI0 */
#define MMSYS_RDMA0_SEL_IN      0xF28
#define MMSYS_DSI0_SEL_IN       0xF30           /* 0 RDMA0, 1 DITHER0 */

/* OVL0 0x14005000, OVL0_2L 0x14006000 */
#define OVL_INTSTA              0x008           /* a bit is cleared by writing 0 to it */
#define OVL_INT_FME_UND         (1u << 2)
#define OVL_EN                  0x00C
#define OVL_EN_ON               (1u << 0)
#define OVL_EN_BYPASS_SHADOW    (1u << 22)
#define OVL_ROI_SIZE            0x020           /* height << 16 | width */
#define OVL_SRC_CON             0x02C           /* bit n: layer n on */
#define OVL_L_CON(n)            (0x030 + 0x20 * (n))
#define OVL_L_CON_FLIPS         ((1u << 9) | (1u << 10))
#define OVL_L_SRC_SIZE(n)       (0x038 + 0x20 * (n))
#define OVL_L_PITCH(n)          (0x044 + 0x20 * (n))
#define OVL_FLOW_CTRL_DBG       0x240
#define OVL_FSM(v)              ((v) & 0x3FFu)
#define OVL_FSM_IDLE            0x001u
#define OVL_FSM_WAIT_SOF        0x002u
#define OVL_FSM_ENG_ACT         0x020u
#define OVL_ADDCON_DBG          0x244
#define OVL_ROW(v)              (((v) >> 16) & 0x1FFFu)
#define OVL_L_ADDR(n)           (0xF40 + 0x20 * (n))
#define OVL0_LAYERS             4u
#define OVL0_2L_LAYERS          2u

/* RDMA0 0x14007000 */
#define RDMA_INT_STATUS         0x004           /* a bit is cleared by writing 0 to it */
#define RDMA_INT_UNDERRUN       ((1u << 3) | (1u << 4))     /* the frame's end too early, the FIFO empty */
#define RDMA_GLOBAL_CON         0x010           /* bit 0 on, bit 1 memory mode (0: direct link from OVL) */

/* DSI0 0x14013000 */
#define DSI_INTEN               0x008
#define DSI_INTSTA              0x00C           /* a bit is cleared by writing 0 to it */
#define DSI_INT_FRAME_DONE      (1u << 4)
#define DSI_INT_UNDERRUN        (1u << 12)
#define DSI_MODE_CTRL           0x014           /* bits 1:0, 0 command mode */
#define DSI_VSA_NL              0x020
#define DSI_VBP_NL              0x024
#define DSI_VFP_NL              0x028
#define DSI_VACT_NL             0x02C
#define DSI_STATE_DBG7          0x164
#define DSI_STATE_VFP           (1u << 12)      /* in the vertical front porch */

/* the colour blocks */
#define PQ_EN                   0x000
#define PQ_CFG                  0x020           /* bit 0 relay */
#define PQ_SIZE                 0x030
#define COLOR_CFG_MAIN          0x400           /* bit 7 bypass (relay) */
#define CCORR_COEF(i)           (0x080 + 4 * (i))
#define CCORR_SHADOW            0x0A0
#define CCORR_OFFSET(i)         (0x100 + 4 * (i))
#define DITHER_REG(i)           (0x100 + 4 * (i))
#define DITHER_SHADOW           0x15C

/* ---- the blocks GPU0's memory ranges may hold ---- */

enum {
    MTD_OVL, MTD_OVL2L, MTD_RDMA, MTD_DSI, MTD_MMSYS,
    MTD_COLOR, MTD_CCORR, MTD_AAL, MTD_GAMMA, MTD_POSTMASK, MTD_DITHER,
    MTD_BLOCKS
};

#define MTD_MAPS                8
#define MTD_IRQS                8

/* What the firmware left in the colour blocks and MMSYS. */
typedef struct _MTD_COLOR_FOUND {
    ULONG RdmaSout, DitherMout, RdmaSelIn, DsiSelIn, Cg;
    ULONG ColorMain, AalEn, AalCfg, GammaEn, GammaCfg, PostmaskEn, PostmaskCfg;
} MTD_COLOR_FOUND;

/* The display IOMMU lease: the calls this driver makes of the multimedia
 * IOMMU's owner (docs/MT6789-DISPLAY.md, "The IOMMU lease"), filled in
 * from the interface it publishes (iommu_mt6789.c Bind), which has
 * entered the framebuffer at its own physical address and reserved the
 * window. Map and Unmap change entries inside the window only and
 * invalidate nothing; Invalidate drops the IOMMU's cached entries for a
 * range and returns when that is done. Map, Unmap and Invalidate at
 * APC_LEVEL or below; Ports at any IRQL up to the display's interrupt
 * (register writes only); Faults at DISPATCH_LEVEL or below; Release at
 * PASSIVE_LEVEL. The calls are those of MTK_MM_IOMMU_DISPLAY_INTERFACE
 * (drivers/common/MtkMmIommuInterface.h); the file object opened on the
 * owner and the interface's reference are held until Unbind. */
typedef struct _MTD_IOMMU {
    PVOID Context;
    ULONGLONG Token;
    ULONG WindowBase, WindowSize;
    NTSTATUS (NTAPI *Map)(PVOID Context, ULONGLONG Token, ULONG Iova, const PFN_NUMBER *Pfn, ULONG Pages);
    VOID (NTAPI *Unmap)(PVOID Context, ULONGLONG Token, ULONG Iova, ULONG Pages);
    NTSTATUS (NTAPI *Invalidate)(PVOID Context, ULONGLONG Token, ULONG Iova, ULONG Bytes);
    NTSTATUS (NTAPI *Ports)(PVOID Context, ULONGLONG Token, ULONG Ovl, BOOLEAN Translate);
    ULONG (NTAPI *Faults)(PVOID Context, ULONGLONG Token, PULONG LastIova);
    VOID (NTAPI *Release)(PVOID Context, ULONGLONG Token);
    PINTERFACE_DEREFERENCE Dereference;
    PFILE_OBJECT File;
} MTD_IOMMU;

/* A back buffer's owner in the IO address slots: below any allocation's
 * address. */
#define MTD_IO_BACK_OWNER(i)    ((mts_u64)(i) + 1u)
#define MTD_IO_BACK_OWNERS      ((mts_u64)MTS_BACK_MAX)

typedef struct _MW_MTDISP {
    /* the mappings, and each block in them (NULL: not among GPU0's ranges) */
    PUCHAR MapVa[MTD_MAPS];
    SIZE_T MapLen[MTD_MAPS];
    ULONG Maps;
    PUCHAR Blk[MTD_BLOCKS];
    ULONG Have;                         /* 1 << MTD_* */
    ULONG Irqs, IrqVector[MTD_IRQS];    /* GPU0's interrupts, as the translated list gives them */
    BOOLEAN DsiIrq;                     /* one of them is GSIV 333, DSI0's */

    /* the layer the firmware scans out from the framebuffer */
    PUCHAR Ovl;
    ULONG OvlIndex, Layer;
    ULONG LayerCon, LayerPitch, OvlEn;
    ULONG Active, Total, VsaVbp;        /* rows */
    ULONG LeadRows;                     /* the blank closes this many rows before the next row 0 */
    ULONG FsmSeen;                      /* the states seen while checking, ORed */

    volatile LONG Mode;                 /* MTD_MODE_* */
    ULONG Why;                          /* MTD_WHY_*: why the mode is not higher */
    ULONG Setting;                      /* ScanOut */
    BOOLEAN Paused;                     /* out of D0, or not clocked in it: OVL reads the framebuffer, no
                                         * register is touched */
    BOOLEAN Bugcheck;
    volatile LONG WantFallback;         /* MTD_WHY_*: the copy thread is to go to copying */

    /* back buffers, write-combined, physically contiguous, below 4 GB */
    PUCHAR BackVa[MTS_BACK_MAX];
    PHYSICAL_ADDRESS BackPa[MTS_BACK_MAX];
    SIZE_T BackBytes;
    ULONG Backs;

    /* under the interrupt's lock */
    MTS_FLIPS F;
    MTS_PHASE Ph;
    LONG TakenSeq;                      /* the newest flip copied or queued */
    ULONG Ticks, SampleTicks, AimedTicks, Unlocked;
    BOOLEAN SampleNext;                 /* the next tick is aimed inside the picture, to sample the phase */
    BOOLEAN LockRecorded;
    ULONG DeferStreak, LateLatch, Spins, SpinUs;
    ULONG ReadbackBad, UnderflowChecks;
    ULONG Underflows, RdmaUnderruns, DsiUnderruns;  /* looks that found OVL's, RDMA0's, DSI0's */

    /* 2b: DSI0's frame done */
    BOOLEAN DsiIrqOn;                   /* FRAME_DONE enabled by this driver */
    BOOLEAN IrqProbe;                   /* enabled, not yet seen to arrive */
    BOOLEAN IrqParked;                  /* masked while dxgkrnl wants no vsync and nothing waits */
    BOOLEAN SkipPeriod;                 /* the next FRAME_DONE follows a park: no period from it */
    ULONG ProbeTicks, SilentTicks;
    ULONG64 LastFrameDone;              /* interrupt time */
    ULONG64 FrameDoneSum;
    ULONG FrameDoneN, FrameDones, IrqOther;

    /* counters */
    ULONG DirectMaps, DirectWhy[MTS_DIRECT_REASONS], Direct;
    ULONG Copies, CopyNoBack, CopyStale, CopySkips;
    ULONG64 CopyTicks, CopyMaxTicks;
    ULONG Fallbacks, LastRot, LastRotHow;

    /* the display IOMMU (iommu_mt6789.c); slot states change under the
     * interrupt's lock, entries under MmuLock */
    MTI_SPACE Io;
    MTD_IOMMU Lease;
    BOOLEAN IoBound;                    /* the lease is held */
    ULONG IoSetting;                    /* ScanIommu */
    ULONG IoFaults, IoFaultAddr;        /* as the lease last reported them */
    ULONG IoMapFails, IoRefused, IoUnsafe;  /* entries failed, flips refused, slots kept */

    /* the lease's life: the owner arriving after the start, going, coming
     * back (MTI_LIFE in mtiova_calc.h). Lock order: IoLock, then CopyLock,
     * then MmuLock, then the interrupt's lock. Lease, IoBound and Io as a
     * whole change only with IoLock, CopyLock and MmuLock all held. */
    struct _MW_ADAPTER *IoA;
    KMUTEX IoLock;                      /* a bind, a hand-back, a power change: one at a time */
    KSPIN_LOCK IoLifeLock;              /* IoLife, IoQueued */
    MTI_LIFE IoLife;
    BOOLEAN IoQueued;                   /* the worker is queued or running */
    PIO_WORKITEM IoWork;
    PVOID IoArrival;                    /* the owner's interface arriving */
    PVOID volatile IoTarget;            /* the owner's device: query-remove, removal, cancel */
    EX_RUNDOWN_REF IoCalls;             /* the notifications' callbacks and the worker, until the stop */
    EX_RUNDOWN_REF IoUse;               /* Faults at DISPATCH_LEVEL, until a hand-back */
    ULONG IoStartPaths;                 /* the owner's interfaces the start's bind found */

    /* colour (color_mt6789.c) */
    MTD_COLOR_FOUND Found;
    MTC_CCORR CcorrFound;
    MTC_DITHER DitherFound;
    BOOLEAN ColorPath, ColorUsable, ColorActive, DitherSet;
    ULONG ColorWhy, ColorDither;
    ULONG ColorGains[3];                /* 16.16, what CCORR holds now */
    ULONG ColorSets, ColorUnsynced, ColorRefused;
} MW_MTDISP;

#define MTD_MODE_COPY           0       /* every flip copied into the framebuffer the panel shows */
#define MTD_MODE_BLANK          2       /* 2a: the layer's address switched in the blank, found by timer and line counter */
#define MTD_MODE_FRAMEDONE      3       /* 2b: the same from DSI0's frame-done interrupt */

#define MTD_WHY_NONE            0
#define MTD_WHY_SETTING         1       /* ScanOut 0 */
#define MTD_WHY_NO_OVL          2       /* OVL0 not among GPU0's ranges */
#define MTD_WHY_NO_LAYER        3       /* no layer that is on reads the framebuffer */
#define MTD_WHY_SHADOW          4       /* OVL's shadow registers not bypassed */
#define MTD_WHY_LAYOUT          5       /* the layer's size or pitch is not the framebuffer's */
#define MTD_WHY_FLIPPED         6       /* the firmware flips the layer */
#define MTD_WHY_RDMA            7       /* RDMA0 not in direct link */
#define MTD_WHY_DSI_CMD         8       /* DSI0 in command mode */
#define MTD_WHY_FSM             9       /* OVL's state never read as both fetching and waiting */
#define MTD_WHY_BUFFERS         10      /* fewer than two back buffers */
#define MTD_WHY_FB_HIGH         11      /* the framebuffer is above 4 GB */
#define MTD_WHY_NO_MEMORY       12
#define MTD_WHY_DEFER           13      /* fallback: a flip waited 2 s for a blank */
#define MTD_WHY_READBACK        14      /* fallback: the layer's address is not what was written */
#define MTD_WHY_UNDERFLOW       15      /* fallback: OVL underflowed at 8 checks in a row */
#define MTD_WHY_STATE           16      /* fallback: OVL or the layer no longer as found */
#define MTD_WHY_NO_IRQ          17      /* 2b: no GSIV 333 among GPU0's interrupts, or no DSI0 range */
#define MTD_WHY_IRQ_SILENT      18      /* 2b: FRAME_DONE enabled and never arrived */
#define MTD_WHY_IRQ_STOPPED     19      /* 2b: FRAME_DONE stopped arriving */
#define MTD_WHY_ESCAPE          20      /* the scan-out escape asked for copying */
#define MTD_WHY_IOMMU_FAULT     21      /* fallback: the IOMMU reported a fault on OVL's ports */
#define MTD_WHY_IOMMU_STATE     22      /* fallback: an IO address OVL was to read was not entered */

#define MTD_COLOR_WHY_OK        0
#define MTD_COLOR_WHY_SETTING   1       /* Gamma 0 */
#define MTD_COLOR_WHY_RANGES    2       /* MMSYS, CCORR0, DITHER0 or OVL not among GPU0's ranges */
#define MTD_COLOR_WHY_PATH      3       /* the colour blocks are not between RDMA0 and DSI0 */
#define MTD_COLOR_WHY_CLOCKS    4       /* a colour block's clock is gated */

/* scanout_mt6789.c, for color_mt6789.c and iommu_mt6789.c */
#define MtdSync MwSynchronize   /* iommu_mt6789.c's name for it */
BOOLEAN MtdWaitBlank(MW_ADAPTER *A, MW_MTDISP *D, ULONG MaxUs);
void MtdToFb(MW_ADAPTER *A, MW_MTDISP *D);
ULONG64 MtdNow(void);
BOOLEAN MtdInBlank(MW_MTDISP *D);

/* scanout_mt6789.c, for panel_mt6789.c: whether DSI0 may be read or written
 * (MMSYS passes its clock); any IRQL. For command.c: DxgkDdiGetScanLine's
 * answer, FALSE without one. */
BOOLEAN MtdDsiClocked(MW_ADAPTER *A);
BOOLEAN MwScanLine(MW_ADAPTER *A, BOOLEAN *InBlank, UINT *Line);
/* panel_mt6789.c, for display.c: the bugcheck screen's light. FALSE if the
 * panel is dark and one register write cannot light it. Any IRQL. */
BOOLEAN MwPanelBugcheck(MW_ADAPTER *A);

/* iommu_mt6789.c */
void MtdIoInit(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoStart(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoWatch(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoQuiet(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoHold(MW_MTDISP *D);
void MtdIoLet(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN D0);
BOOLEAN MtdIoMap(MW_ADAPTER *A, MW_MTDISP *D, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Count);
BOOLEAN MtdIoUnmap(MW_ADAPTER *A, MW_MTDISP *D, ULONG I);
ULONG MtdIoCheck(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoFallback(MW_ADAPTER *A, MW_MTDISP *D);
ULONG MtdIoPower(MW_ADAPTER *A, MW_MTDISP *D);
void MtdIoStop(MW_ADAPTER *A, MW_MTDISP *D);

/* color_mt6789.c */
void MtdColorStart(MW_ADAPTER *A, MW_MTDISP *D);
void MtdColorResume(MW_ADAPTER *A, MW_MTDISP *D);
void MtdColorStop(MW_ADAPTER *A, MW_MTDISP *D);

static __inline ULONG MtdR(PUCHAR Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __inline void MtdW(PUCHAR Base, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), V);
}

#endif /* MALI_SOC_MT6789 */
