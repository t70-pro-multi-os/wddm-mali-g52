/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The MediaTek MT6789 around its Mali-G57 MC2, shared by malikm and
 * maliwddm: which of GPU0's resources is which, the GPU's power (rails, MFG
 * power domains, MFGPLL, clock gates), the firmware framebuffer's checks and
 * the durable record of what each start did.
 *
 *   mt6789_calc.c   tables and checks: resources by address, the operating
 *                   points, DFBI, the framebuffer format, the record ring.
 *   mt6789_power.c  the power sequence, against the MT_IO functions.
 *   mt6789_host.c   the Windows side: the SoC power driver's MFG power lease
 *                   (Mu-Silicium MtkSpm, ACPI SPM0), the MFG_TOP mapping and
 *                   the record in the registry.
 *
 * The first two make no WDK call, so tests/mt6789-host runs them on a model
 * of the SoC. docs/MT6789-POWER.md has the sequence and where each value
 * comes from, docs/MT6789-RECORD.md the record's layout.
 */
#pragma once
#include <ntddk.h>

/* ---- GPU0's resources, by address ---- */

#define MT_GPU_PA               0x13000000ULL   /* the Mali's registers */
#define MT_GPU_SIZE             0x4000u
#define MT_MFGTOP_PA            0x13FBF000ULL   /* mfg_top_config */
#define MT_MFGTOP_SIZE          0x1000u
/* The display's blocks GPU0 may also list: told from the two above here,
 * mapped by address by maliwddm's scan-out and colour (scanout_mt6789.c,
 * docs/MT6789-DISPLAY.md). */
#define MT_OVL_PA               0x14005000ULL   /* OVL0 and OVL0_2L */
#define MT_DSI_PA               0x14013000ULL
#define MT_PWM_PA               0x1100E000ULL   /* DISP_PWM0 */
#define MT_RDMA_PA              0x14007000ULL   /* RDMA0 */
#define MT_MMSYS_PA             0x14000000ULL   /* mmsys_config: routing and clock gates */
#define MT_PQ_PA                0x14009000ULL   /* COLOR0 to DITHER0 */
#define MT_PQ_SIZE              0x7000u

typedef struct _MT_RES {
    ULONG64 Start;
    ULONG Length;
} MT_RES;

#define MT_HAVE_GPU             0x01u
#define MT_HAVE_MFGTOP          0x02u
#define MT_HAVE_OVL             0x04u
#define MT_HAVE_DSI             0x08u
#define MT_HAVE_PWM             0x10u
#define MT_HAVE_RDMA            0x20u
#define MT_HAVE_MMSYS           0x40u
#define MT_HAVE_PQ              0x80u

typedef struct _MT_RES_PICK {
    ULONG Have;                 /* MT_HAVE_* */
    ULONG Gpu, MfgTop;          /* their indices in the list */
    ULONG Unknown;              /* ranges at none of the addresses above */
    ULONG Short;                /* a known address with a range shorter than the block */
} MT_RES_PICK;

/* The memory ranges of GPU0, in any order: a range is what its address
 * says, never what its position says, and is at least the block's length.
 * STATUS_SUCCESS with the GPU and MFG_TOP both found exactly once,
 * STATUS_DEVICE_CONFIGURATION_ERROR otherwise (Have says what was found). */
NTSTATUS MtResPick(const MT_RES *Res, ULONG Count, MT_RES_PICK *Pick);

/* ---- the operating points ----
 * The T70 Pro's mtk_gpufreq_mt6789.ko g_default_gpu table: frequency, the
 * two rails, the MFGPLL post-divider. No other voltage is ever written. */
typedef struct _MT_OPP {
    ULONG Khz;
    ULONG VgpuUv, VsramUv;
    ULONG Posdiv;               /* MFGPLL post-divider, as a power of two */
} MT_OPP;

#define MT_OPP_COUNT            45u
#define MT_OPP_FIXED            44u             /* 390 MHz, VGPU 675 mV, VSRAM_GPU 750 mV */
extern const MT_OPP MtOpp[MT_OPP_COUNT];

/* MFGPLL_CON1's post-divider and PCW for a rate (Linux clk-pll's
 * calculation for a 26 MHz reference and a 22-bit, 14-fraction-bit PCW),
 * and the rate a CON1 gives. 0 if the rate cannot be made. */
ULONG MtPllCon1(ULONG Khz, ULONG Posdiv);
ULONG MtPllHz(ULONG Con1);
/* Both rails select in 6.25 mV steps from 0.5 V, 7 bits. FALSE off a step. */
BOOLEAN MtRailSel(ULONG Uv, ULONG *Sel);
/* TRUE if the pair is a row of the table. */
BOOLEAN MtRailPairInTable(ULONG VgpuUv, ULONG VsramUv);
/* TRUE if the voltage is one the table gives the rail (0 VGPU, 1 VSRAM). */
BOOLEAN MtRailInTable(ULONG Rail, ULONG Uv);

/* ---- the firmware framebuffer ---- */

/* The DFBI method's record, 48 bytes, little endian (as the ACPI DISP
 * device's DFBI that Mu-Silicium's MtkDisplay reads). */
typedef struct _MT_DFBI {
    ULONG Ready, Revision;
    ULONG64 Base, RegionSize;
    ULONG Width, Height, Pitch, Format;  /* Format 1: B8G8R8X8, 32 bits */
    ULONG64 Reserved;
} MT_DFBI;
C_ASSERT(sizeof(MT_DFBI) == 48);

/* MtkDisplay's checks (Framebuffer.c MtkFbValidateHandoff). */
BOOLEAN MtDfbiValid(const MT_DFBI *D);

/* What dxgkrnl handed over (DxgkCbAcquirePostDisplayOwnership) against
 * DFBI: 0 when they agree, else MT_FB_DIFF_* bits. */
#define MT_FB_DIFF_BASE         0x01u
#define MT_FB_DIFF_WIDTH        0x02u
#define MT_FB_DIFF_HEIGHT       0x04u
#define MT_FB_DIFF_PITCH        0x08u
#define MT_FB_DIFF_FORMAT       0x10u
#define MT_FB_DIFF_SIZE         0x20u   /* Pitch * Height past the region */
ULONG MtFbCompare(const MT_DFBI *D, ULONG64 Pa, ULONG Width, ULONG Height, ULONG Pitch, ULONG D3dFormat);

/* dxgkrnl's format for the firmware framebuffer, as the driver takes it.
 * The GOP framebuffer is 32-bit BGRX. Mu-Silicium's MtkDisplay takes
 * D3DDDIFMT_R8G8B8 (20) with a pitch of four bytes a pixel as X8R8G8B8
 * (22), the same memory, and so does this driver; which of the two dxgkrnl
 * reports is recorded (MT_STEP_POST_DISPLAY). Returns the format to use,
 * or 0 for one the driver cannot show. */
#define MT_D3DFMT_R8G8B8        20u
#define MT_D3DFMT_A8R8G8B8      21u
#define MT_D3DFMT_X8R8G8B8      22u
ULONG MtFbFormat(ULONG D3dFormat, ULONG Width, ULONG Pitch);

/* ---- the record ----
 * A ring in one REG_BINARY value, "Mt6789Record", in the device's Device
 * Parameters key, shared by maliwddm ('W') and malikm ('K'): whichever is
 * bound to GPU0 continues it. Entries are appended at any IRQL without a
 * lock; docs/MT6789-RECORD.md has the layout for a decoder. */

#define MT_REC_VALUE            L"Mt6789Record"
#define MT_REC_MAGIC            0x47523754u     /* "T7RG" */
#define MT_REC_VERSION          1u
#define MT_REC_CAPACITY         511u

#pragma pack(push, 4)
typedef struct _MT_REC_HEADER {
    ULONG Magic;
    USHORT Version, HeaderSize;
    USHORT EntrySize, Capacity;
    volatile LONG Next;         /* entries written since the ring was made; the next is at Next % Capacity */
    ULONG Session;              /* starts recorded since the ring was made */
    ULONG Reserved[3];
} MT_REC_HEADER;

typedef struct _MT_REC_ENTRY {
    volatile ULONG Seq;         /* Next after the entry was claimed; 0 while it is written */
    UCHAR Writer;               /* 'W' maliwddm, 'K' malikm */
    UCHAR Session;              /* the header's Session, low byte */
    USHORT Step;                /* MT_STEP_* or MK_STEP_*, with MT_STEP_BEGIN */
    ULONG Status;               /* NTSTATUS */
    ULONG TimeMs;               /* interrupt time, ms since boot */
    ULONG V[4];
} MT_REC_ENTRY;
#pragma pack(pop)
C_ASSERT(sizeof(MT_REC_HEADER) == 32);
C_ASSERT(sizeof(MT_REC_ENTRY) == 32);

#define MT_REC_BYTES            (sizeof(MT_REC_HEADER) + MT_REC_CAPACITY * sizeof(MT_REC_ENTRY))

/* A ring as read back (Bytes of it, 0 for none) becomes this start's:
 * kept and continued if it is a ring of this layout, else started over;
 * Session counts this start. Buf is MT_REC_BYTES. */
void MtRecAdopt(PUCHAR Buf, ULONG Bytes);
/* One entry; any IRQL, any number of writers at once. Returns its Seq. */
ULONG MtRecAppend(PUCHAR Buf, UCHAR Writer, ULONG Step, NTSTATUS Status, ULONG TimeMs,
                  ULONG A, ULONG B, ULONG C, ULONG D);

#define MT_STEP_BEGIN           0x8000u         /* ORed in: written and flushed before a step that can hang */

/* the start, the lease, the display (V: see docs/MT6789-RECORD.md) */
#define MT_STEP_START           0x01u
#define MT_STEP_RESOURCES       0x02u
#define MT_STEP_SPM_FIND        0x03u
#define MT_STEP_SPM_QUERY       0x04u
#define MT_STEP_SPM_ACQUIRE     0x05u
#define MT_STEP_SPM_ENTER       0x06u
#define MT_STEP_SPM_LEAVE       0x07u
#define MT_STEP_SPM_RELEASE     0x08u
#define MT_STEP_MFGTOP_MAP      0x09u
#define MT_STEP_POST_DISPLAY    0x0Au
#define MT_STEP_POST_FB         0x0Bu
#define MT_STEP_DFBI            0x0Cu
#define MT_STEP_DFBI_FB         0x0Du
#define MT_STEP_EDID            0x0Eu
#define MT_STEP_START_DONE      0x0Fu

/* the survey before power-on: what was on */
#define MT_STEP_SURVEY_SPM      0x10u
#define MT_STEP_SURVEY_BUS      0x11u
#define MT_STEP_SURVEY_CLK      0x12u
#define MT_STEP_SURVEY_RAILS    0x13u

/* power on, in this order */
#define MT_STEP_RAIL_SELECT     0x20u
#define MT_STEP_VGPU_ON         0x21u
#define MT_STEP_VSRAM_ON        0x22u
#define MT_STEP_MFG_ON(n)       (0x23u + (n))   /* MFG0..MFG3: 0x23..0x26 */
#define MT_STEP_BUS_RELEASE     0x27u
#define MT_STEP_REF_ON          0x28u
#define MT_STEP_PLL_PROGRAM     0x29u
#define MT_STEP_PLL_ON          0x2Au
#define MT_STEP_MUX_PLL         0x2Bu
#define MT_STEP_BG3D_ON         0x2Cu
#define MT_STEP_MFGTOP_CONFIG   0x2Du
#define MT_STEP_MFGTOP_DCM      0x2Eu
#define MT_STEP_ON_DONE         0x2Fu

/* power off, in this order */
#define MT_STEP_BUS_IDLE        0x30u
#define MT_STEP_BG3D_OFF        0x31u
#define MT_STEP_MUX_REF         0x32u
#define MT_STEP_PLL_OFF         0x33u
#define MT_STEP_MFG_OFF(n)      (0x34u + (n))   /* MFG0..MFG3: 0x34..0x37, run 3, 2, 1, 0 */
#define MT_STEP_BUS_PROTECT     0x38u
#define MT_STEP_REF_OFF         0x39u
#define MT_STEP_VSRAM_OFF       0x3Au
#define MT_STEP_VGPU_OFF        0x3Bu
#define MT_STEP_OFF_DONE        0x3Fu

#define MT_STEP_UNWIND          0x40u           /* a failed power-on turns off what it turned on */
#define MT_STEP_CLEAR           0x41u           /* the survey found something on: off first */

/* 0x50..0x60: the GPU itself, from maligpu.c (MK_STEP_*) */

#define MT_STEP_DSTATE          0x70u           /* maliwddm SetPowerState / malikm D0 entry and exit */
#define MT_STEP_STOP            0x71u
#define MT_STEP_GUARD           0x72u           /* the start guard's verdict (MtGuardDecide) */

/* TRUE for an entry that is flushed to disk before the driver goes on: a
 * BEGIN, a failure, and the end of each sequence (the power sequences, the
 * GPU's start and stop, a driver start and stop, the guard), so that a
 * record whose newest sequence entry on disk is a BEGIN means a hang there,
 * not a crash elsewhere before the lazy flush. */
BOOLEAN MtRecHard(ULONG Step, NTSTATUS Status);

/* ---- the start guard ----
 * maliwddm starts at every boot, malikm at every boot it is enabled. If a
 * power sequence hung the SoC, the record's newest entry of the sequences
 * is a BEGIN with nothing after it, and the next start would hang the same
 * way. So each start reads the record first (MtGuardScan, on the ring as
 * MtRecOpen read it back) and, when a step hung, does not touch the GPU's
 * power: it writes a GUARD entry naming the step and fails. The GUARD
 * entry carries the step on, so every later start refuses too, also after
 * the BEGIN itself has left the ring. Mt6789GuardOverride = 1 (REG_DWORD)
 * under the driver's service Parameters key lets one start try anyway; the
 * driver deletes the value, on disk, before that try. A try that does not
 * reach a step of the sequences leaves the guard as it was. */

#define MT_GUARD_VALUE          L"Mt6789GuardOverride"

/* The steps of the power sequences (0x20..0x41) and of the GPU's own
 * start and stop (maligpu.h, 0x50..0x60): a BEGIN entry of one marks a step
 * that can hang the SoC, any other entry of one says the sequence came back
 * that far. */
BOOLEAN MtStepInSequence(ULONG Step);

typedef struct _MT_GUARD {
    BOOLEAN Hung;               /* a step hung: the newest sequence entry is a BEGIN, or a GUARD that refused */
    ULONG Step;                 /* that step, without MT_STEP_BEGIN; else the newest that came back; 0 none */
    ULONG Seq;                  /* its entry's Seq */
    ULONG Who;                  /* its entry's Writer | Session << 8 */
} MT_GUARD;

/* The ring as read back, before this start appends to it. Entries being
 * written when the value was saved (Seq 0) are passed over; so are GUARD
 * entries that let a start go on. */
void MtGuardScan(const UCHAR *Buf, MT_GUARD *G);

/* GUARD's V[3]; V[0] to V[2] are MT_GUARD's Step, Seq and Who. */
#define MT_GUARD_GO             0u      /* nothing hung: the start goes on */
#define MT_GUARD_REFUSED        1u      /* a step hung, no override: the start fails */
#define MT_GUARD_OVERRIDE       2u      /* a step hung, the override was 1 and is deleted: one try */
#define MT_GUARD_UNCLEARED      3u      /* a step hung, the override could not be deleted: the start fails */
#define MT_GUARD_STALE          4u      /* nothing hung; an override that was 1 is deleted */

/* What a refused start fails with. */
#define MT_GUARD_STATUS         STATUS_DEVICE_HARDWARE_ERROR

typedef struct _MT_GUARD_IO {
    void *Ctx;
    /* The override's value; FALSE when it is not there. */
    BOOLEAN (*Read)(void *Ctx, ULONG *Value);
    /* Delete it, on disk before returning. */
    NTSTATUS (*Clear)(void *Ctx);
} MT_GUARD_IO;

/* The verdict for this start: STATUS_SUCCESS to go on, MT_GUARD_STATUS to
 * fail. V gets the GUARD entry's values. Io NULL: no override can be set.
 * Only a value of exactly 1 is an override; it is deleted when it is used,
 * and also when nothing hung, so none is left set for a later hang. */
NTSTATUS MtGuardDecide(const MT_GUARD *G, const MT_GUARD_IO *Io, ULONG V[4]);

/* 0x80..0x9F: the panel, from maliwddm (panel_calc.h, docs/MT6789-PANEL.md) */
#define MT_STEP_PANEL_OPEN      0x80u           /* GPU0's connections and PNLG */
#define MT_STEP_PANEL_PWM       0x81u           /* DISP_PWM0 as the firmware left it */
#define MT_STEP_PANEL_DSI       0x82u           /* DSI0 as the firmware left it */
#define MT_STEP_PANEL_BRIDGE    0x83u           /* the bridge's chip number and firmware version */
#define MT_STEP_PANEL_LEVEL     0x84u           /* a brightness level */
#define MT_STEP_PANEL_CAP       0x85u           /* the thermal cap */
#define MT_STEP_PANEL_GPIO_OPEN 0x86u
#define MT_STEP_PANEL_GPIO      0x87u           /* a pin write that failed */
#define MT_STEP_PANEL_OFF_BL    0x88u
#define MT_STEP_PANEL_OFF_DSI   0x89u
#define MT_STEP_PANEL_OFF_RAILS 0x8Au
#define MT_STEP_PANEL_OFF       0x8Bu
#define MT_STEP_PANEL_ON_RAILS  0x8Cu
#define MT_STEP_PANEL_ON_DSI    0x8Du
#define MT_STEP_PANEL_ON_BL     0x8Eu
#define MT_STEP_PANEL_ON        0x8Fu
#define MT_STEP_PANEL_UNWIND    0x90u           /* a sequence failed and went back */
#define MT_STEP_PANEL_FOUND     0x91u           /* the adapter back in D0: the panel as found */
#define MT_STEP_PANEL_STOP      0x92u

/* 0xC0..0xCF: the GPU's runtime power, from maliwddm (fstate_calc.h,
 * docs/MT6789-RUNTIME-POWER.md) */
#define MT_STEP_RPM_DECLARE     0xC0u           /* what dxgkrnl was told */
#define MT_STEP_RPM_F           0xC1u           /* an F-state request done */
#define MT_STEP_RPM_OFF         0xC2u           /* the GPU off: F1 and the hold-off over, or D3 */
#define MT_STEP_RPM_ON          0xC3u           /* the GPU on: F0, D0, or a submission */
#define MT_STEP_RPM_BUSY        0xC4u           /* an off put back: work in flight */
#define MT_STEP_RPM_WAKE        0xC5u           /* a submission found the GPU off */
#define MT_STEP_RPM_SLOW        0xC6u           /* an F0 took longer than declared */
#define MT_STEP_RPM_TDR         0xC7u           /* a reset with the GPU held: no bringup */
#define MT_STEP_RPM_CONTROL     0xC8u           /* DxgkDdiPowerRuntimeControlRequest */
#define MT_STEP_RPM_REFUSED     0xC9u           /* an F-state request no component has */
#define MT_STEP_RPM_STOP        0xCAu

/* 0xA0..0xBF: maliwddm's scan-out, colour and display IOMMU (scanout_mt6789.c,
 * color_mt6789.c, iommu_mt6789.c) */
#define MT_STEP_SCAN_RESOURCES  0xA0u
#define MT_STEP_SCAN_FIND       0xA1u
#define MT_STEP_SCAN_CHECK      0xA2u
#define MT_STEP_SCAN_BUFFERS    0xA3u
#define MT_STEP_SCAN_MODE       0xA4u
#define MT_STEP_SCAN_LOCK       0xA5u
#define MT_STEP_SCAN_IRQ        0xA6u
#define MT_STEP_SCAN_FALLBACK   0xA7u
#define MT_STEP_SCAN_ROTATE     0xA8u
#define MT_STEP_SCAN_POWER      0xA9u
#define MT_STEP_SCAN_STOP       0xAAu
#define MT_STEP_COLOR_PATH      0xABu
#define MT_STEP_COLOR_STATE     0xACu
#define MT_STEP_COLOR_STATE2    0xADu
#define MT_STEP_COLOR_SET       0xAEu
#define MT_STEP_SCAN_IOMMU      0xAFu

/* ---- the power sequence ---- */

/* The four regions of the MFG power lease (MTK_MFG_POWER_REGION), and
 * GPU0's own MFG_TOP. */
#define MT_R_SPM                0u              /* 0x10006000 */
#define MT_R_INFRA              1u              /* 0x10001000, INFRACFG_AO */
#define MT_R_TOPCKGEN           2u              /* 0x10000000 */
#define MT_R_APMIXED            3u              /* 0x1000C000 */
#define MT_R_MFGTOP             4u              /* 0x13FBF000 */

typedef struct _MT_IO {
    void *Ctx;
    NTSTATUS (*Rd)(void *Ctx, ULONG Region, ULONG Off, ULONG *Value);
    NTSTATUS (*Wr)(void *Ctx, ULONG Region, ULONG Off, ULONG Value);
    NTSTATUS (*PmicRd)(void *Ctx, ULONG Addr, USHORT *Value);
    NTSTATUS (*PmicWr)(void *Ctx, ULONG Addr, USHORT Value);
    void (*DelayUs)(void *Ctx, ULONG Us);
    /* One entry of the record. May be NULL. */
    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
} MT_IO;

typedef struct _MT_POWER {
    MT_IO Io;
    BOOLEAN On;                 /* MtPowerOn completed; MtPowerOff has not run since */
    BOOLEAN Uncertain;          /* an off sequence stopped where going on could hang the SoC */
    ULONG Hz;                   /* the GPU clock while On, else 0 */
    ULONG FailStep;             /* the step of the last failure, 0 none */
    NTSTATUS IoErr;             /* the first failed access of the step running */
} MT_POWER;

/* Both run with the MFG power lease entered, at PASSIVE_LEVEL.
 *
 * MtPowerOn: a survey of the registers and the rails; whatever is found on
 * is turned off first (MtPowerOff's sequence). Then the stock order at
 * MT_OPP_FIXED: rail selects, VGPU, VSRAM_GPU, MFG0, MFG1 and its bus
 * protection, the mfg_ref gate, MFG2, MFG3, MFGPLL, the mfg_pll_sel mux,
 * the BG3D gate, MFG_TOP. A step that fails is recorded and everything is
 * turned off again before its status is returned.
 *
 * MtPowerOff: from whatever state the registers show, the reverse. It goes
 * on past a gate, mux, PLL or rail step that fails (a rail stays on if the
 * one above it did), and stops where going on could hang the SoC's bus:
 * MFG_TOP's bus not idling, bus protection not taking, a power domain not
 * going off. Then Uncertain is set and the caller gives the lease up as
 * poisoned. Returns the first failure. */
NTSTATUS MtPowerOn(MT_POWER *P);
NTSTATUS MtPowerOff(MT_POWER *P);

/* ---- the Windows side (mt6789_host.c) ---- */
#ifndef MT6789_NO_HOST

#include "MfgPowerInterface.h"

typedef struct _MT_REC {
    PUCHAR Buf;                 /* MT_REC_BYTES, non-paged */
    PUCHAR Copy;                /* what is written to the registry, paged */
    PDEVICE_OBJECT Pdo;
    PIO_WORKITEM Item;          /* flushes appended at DISPATCH_LEVEL */
    KMUTEX Lock;                /* one flush at a time */
    volatile LONG Queued;       /* the work item is queued */
    volatile LONG Pending;      /* appended above DISPATCH_LEVEL: MtRecKick queues it */
    volatile LONG Flushed;      /* Next at the last write to the registry */
    UCHAR Writer;
    MT_GUARD Guard;             /* MtGuardScan of the ring as read back */
    /* While set, this thread's entries that succeeded, made at
     * PASSIVE_LEVEL, are left out (and counted): maliwddm's runtime power
     * after the first transitions of a start, which would otherwise fill
     * the ring and flush the hive at every one
     * (docs/MT6789-RUNTIME-POWER.md). */
    PKTHREAD Quiet;
    volatile LONG Quieted;
} MT_REC;

/* PASSIVE_LEVEL. Reads the ring back from the registry and begins this
 * start's session. IoObject is a driver or device object for the work
 * item. Without memory nothing is recorded and nothing fails. */
void MtRecOpen(MT_REC *R, PDEVICE_OBJECT Pdo, PVOID IoObject, UCHAR Writer);
/* Any IRQL. Written to the registry at once at PASSIVE_LEVEL (and the hive
 * flushed for a BEGIN entry or a failure), from a work item at
 * DISPATCH_LEVEL, and after MtRecKick above that. */
void MtRecPut(MT_REC *R, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
/* The same as an MK_GPU or MT_IO record function: Owner is the MT_REC. */
void MtRecHook(void *Owner, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
/* DISPATCH_LEVEL or below: writes what was appended above it. */
void MtRecKick(MT_REC *R);
/* PASSIVE_LEVEL: the last write and flush; the work item is done after. */
void MtRecClose(MT_REC *R);
/* PASSIVE_LEVEL, right after MtRecOpen and before anything of the GPU's
 * power: the start guard (MtGuardDecide) with the override read from, and
 * deleted in, the key Params (the service's Parameters key, a full
 * registry path; NULL or empty for none). The GUARD entry is written and
 * flushed. STATUS_SUCCESS to go on, MT_GUARD_STATUS to fail the start. */
NTSTATUS MtGuardStart(MT_REC *R, PUNICODE_STRING Params);

typedef struct _MT_HOST {
    MT_REC *Rec;
    PFILE_OBJECT SpmFile;       /* SPM0, open while the lease is held */
    MTK_MFG_POWER_INTERFACE Spm;
    BOOLEAN SpmHave;            /* the interface is referenced */
    BOOLEAN Leased;             /* Token is ours */
    BOOLEAN Poisoned;           /* left with Quarantine: not released */
    ULONGLONG Token;
    volatile ULONG *MfgTop;     /* mapped */
    MT_POWER Power;
} MT_HOST;

/* PASSIVE_LEVEL. Maps MFG_TOP, finds the SoC power driver by its device
 * interface, queries the MFG power interface and takes the lease. On
 * failure nothing is held. */
NTSTATUS MtHostAttach(MT_HOST *H, MT_REC *Rec, PHYSICAL_ADDRESS MfgTop);
/* PASSIVE_LEVEL. The lease given back (kept if poisoned), the interface,
 * SPM0 and the mapping let go. The GPU is powered off first if it is on. */
void MtHostDetach(MT_HOST *H);
/* PASSIVE_LEVEL. MtPowerOn and MtPowerOff inside the lease. */
NTSTATUS MtHostPowerOn(MT_HOST *H);
NTSTATUS MtHostPowerOff(MT_HOST *H);

#endif /* MT6789_NO_HOST */
