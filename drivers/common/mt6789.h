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
/* The display's blocks, which GPU0 also lists for later use: told from the
 * two above and otherwise left alone. */
#define MT_OVL_PA               0x14005000ULL   /* OVL0 and OVL0_2L */
#define MT_DSI_PA               0x14013000ULL
#define MT_PWM_PA               0x1100E000ULL   /* DISP_PWM0 */

typedef struct _MT_RES {
    ULONG64 Start;
    ULONG Length;
} MT_RES;

#define MT_HAVE_GPU             0x01u
#define MT_HAVE_MFGTOP          0x02u
#define MT_HAVE_OVL             0x04u
#define MT_HAVE_DSI             0x08u
#define MT_HAVE_PWM             0x10u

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
#define MT_STEP_PROBATION       0x73u           /* the probation's count of this start (MtProbationCount) */
#define MT_STEP_GPU_TIME        0x74u           /* maliwddm's look at the GPU's timestamp (MtGpuTimeCheck) */
#define MT_STEP_GPU_TIME_BASE   0x75u           /* the same look: where the timestamp stands */

/* TRUE for an entry that is flushed to disk before the driver goes on: a
 * BEGIN, a failure, and the end of each sequence (the power sequences, the
 * GPU's start and stop, a driver start and stop, the guard and the
 * probation's count), so that a record whose newest sequence entry on
 * disk is a BEGIN means a hang there, not a crash elsewhere before the
 * lazy flush. */
BOOLEAN MtRecHard(ULONG Step, NTSTATUS Status);

/* The GPU's timestamp at a start (maliwddm's MwGpuTimeProbe): over a window
 * with the cycle counter running, GpuWindow ticks of GPU_TIMESTAMP against
 * CntWindow of the generic timer (CNTVCT_EL0); over a gap with it stopped,
 * the GPU's ticks less the CntGap ticks of the timer. The verdict for
 * MT_STEP_GPU_TIME: SUCCESS when GPU_STATUS showed the counter running, the
 * timestamp moved at the timer's rate (within 1%) and it kept up with the
 * timer across the gap (within 1% of the gap and 16 ticks), which is what
 * DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY = CNTFRQ_EL0 promises.
 * Else IO_TIMEOUT (never seen running), INVALID_PARAMETER (the timer did
 * not move), DEVICE_NOT_READY (the timestamp did not move),
 * DEVICE_CONFIGURATION_ERROR (another rate), NOT_SUPPORTED (a count of its
 * own that stands still while the counter is stopped). */
NTSTATUS MtGpuTimeCheck(BOOLEAN Running, ULONG64 GpuWindow, ULONG64 CntWindow, LONG64 GapLag, ULONG64 CntGap);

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
 * entries that let a start go on, and those the probation refused. */
void MtGuardScan(const UCHAR *Buf, MT_GUARD *G);

/* GUARD's V[3]; V[0] to V[2] are MT_GUARD's Step, Seq and Who. */
#define MT_GUARD_GO             0u      /* nothing hung: the start goes on */
#define MT_GUARD_REFUSED        1u      /* a step hung, no override: the start fails */
#define MT_GUARD_OVERRIDE       2u      /* a step hung, the override was 1 and is deleted: one try */
#define MT_GUARD_UNCLEARED      3u      /* a step hung, the override could not be deleted: the start fails */
#define MT_GUARD_STALE          4u      /* nothing hung; an override that was 1 is deleted */
#define MT_GUARD_PROBATION      5u      /* nothing hung; the probation refuses: the start fails */

/* What a refused start fails with. */
#define MT_GUARD_STATUS         STATUS_DEVICE_HARDWARE_ERROR

/* ---- the probation ----
 * A start that goes through but leaves the panel dark hangs no step, so
 * the guard has nothing to go by, and the driver would start the same way
 * at every boot. For a driver's first starts, the device-round scripts set
 * Mt6789Probation = N (REG_DWORD, 1 or more) under its service Parameters
 * key. While it is there, every start counts itself in
 * Mt6789ProbationBoots there, on disk before anything of the GPU's power
 * or the display, and the start that makes the count N (or cannot write
 * it) fails the way a refused one does. With N = 3, the third start comes
 * up on the basic display driver. The scripts delete both values once the
 * screen has been seen to work. Nothing of a probation's refusal is
 * carried: without the values, the next start goes on. */

#define MT_PROBATION_VALUE      L"Mt6789Probation"
#define MT_PROBATION_BOOTS      L"Mt6789ProbationBoots"

typedef struct _MT_PROBATION {
    BOOLEAN Set;                /* Mt6789Probation is there, 1 or more */
    ULONG Limit;                /* its value */
    ULONG Boots;                /* this start's count: the one read, plus one */
    NTSTATUS Written;           /* writing that count, flushed */
} MT_PROBATION;

typedef struct _MT_GUARD_IO {
    void *Ctx;
    /* The override's value; FALSE when it is not there. */
    BOOLEAN (*Read)(void *Ctx, ULONG *Value);
    /* Delete it, on disk before returning. */
    NTSTATUS (*Clear)(void *Ctx);
    /* Mt6789Probation and Mt6789ProbationBoots; FALSE when the first is
     * not there, Boots 0 when the second is not. */
    BOOLEAN (*ProbRead)(void *Ctx, ULONG *Limit, ULONG *Boots);
    /* Mt6789ProbationBoots = Boots, on disk before returning. */
    NTSTATUS (*ProbWrite)(void *Ctx, ULONG Boots);
} MT_GUARD_IO;

/* This start's count, while the probation is set: read, one more, written
 * and flushed. Io NULL, or a limit of 0: not set, nothing written. */
void MtProbationCount(const MT_GUARD_IO *Io, MT_PROBATION *P);
/* The probation refuses this start: the count reached the limit, or it
 * could not be written. */
BOOLEAN MtProbationRefuses(const MT_PROBATION *P);

/* The verdict for this start: STATUS_SUCCESS to go on, MT_GUARD_STATUS to
 * fail. V gets the GUARD entry's values. Io NULL: no override can be set.
 * Only a value of exactly 1 is an override; it is deleted when it is used,
 * and also when nothing hung, so none is left set for a later hang.
 * Probation: MtProbationRefuses for this start. A start the probation
 * refuses neither uses nor deletes an override; when a step hung, its
 * verdict is MT_GUARD_REFUSED, which carries the step on as always. */
NTSTATUS MtGuardDecide(const MT_GUARD *G, const MT_GUARD_IO *Io, BOOLEAN Probation, ULONG V[4]);

/* A start's guard, in order: the probation's count, on disk first, and
 * its PROBATION entry (V[0] the count, V[1] the limit; the status that of
 * the write); then the verdict and its GUARD entry. Both go through Rec,
 * as an MT_IO's record function. Returns the verdict's status. */
NTSTATUS MtGuardRun(const MT_GUARD *G, const MT_GUARD_IO *Io,
                    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D),
                    void *RecCtx);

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
 * power or the display: the start guard (MtGuardRun) with the override
 * and the probation read from, and written in, the key Params (the
 * service's Parameters key, a full registry path; NULL or empty for none).
 * The GUARD entry is written and flushed. STATUS_SUCCESS to go on,
 * MT_GUARD_STATUS to fail the start. */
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
