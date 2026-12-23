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
#define MT_HAVE_DISPLAY_ALL     (MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_PWM | \
                                 MT_HAVE_RDMA | MT_HAVE_MMSYS | MT_HAVE_PQ)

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
BOOLEAN MtResFullDisplay(ULONG Have); /* all blocks required before boot-display ownership */
/* Bounds of one ACPI_EVAL_OUTPUT_BUFFER buffer argument (head is the offset
 * of Argument[0].Data). Do not read DataLength bytes merely because they fit
 * the allocation: ACPI's returned Length must cover them too. */
BOOLEAN MtAcpiBufferBounds(ULONG Length, ULONG Count, ULONG Type, ULONG DataLength,
                           ULONG Capacity, ULONG Head, ULONG BufferType, ULONG Min, ULONG Max);

/* ---- the operating points ----
 * The T70 Pro's mtk_gpufreq_mt6789.ko g_default_gpu table: frequency, the
 * two rails, the MFGPLL post-divider. A rail is only ever set to a voltage
 * of its column. Index 0 is the fastest, as in the stock module. */
typedef struct _MT_OPP {
    ULONG Khz;
    ULONG VgpuUv, VsramUv;
    ULONG Posdiv;               /* MFGPLL post-divider, as a power of two */
} MT_OPP;

#define MT_OPP_COUNT            45u
#define MT_OPP_FIXED            44u             /* 390 MHz, VGPU 675 mV, VSRAM_GPU 750 mV */
extern const MT_OPP MtOpp[MT_OPP_COUNT];

/* The fastest row a chip may use: the stock module keeps rows 0..44 for
 * the MT6789T segment (segment id 2) and 7..44 for the MT6789 one (id 1,
 * and any other id); MtOppTopFor below. Without the segment (no devinfo
 * from the firmware) the driver takes MT_OPP_TOP. */
#define MT_OPP_TOP_T            0u              /* 1100 MHz */
#define MT_OPP_TOP              7u              /* 1003 MHz */

/* MFGPLL_CON1's post-divider and PCW for a rate (the stock module's and
 * Linux clk-pll's calculation for a 26 MHz reference and a 22-bit,
 * 14-fraction-bit PCW, rounded to the nearest), and the rate a CON1 gives.
 * 0 if the rate cannot be made. */
ULONG MtPllCon1(ULONG Khz, ULONG Posdiv);
ULONG MtPllHz(ULONG Con1);
/* Both rails select in 6.25 mV steps from 0.5 V, 7 bits. FALSE off a step. */
BOOLEAN MtRailSel(ULONG Uv, ULONG *Sel);
/* TRUE if the pair is a row of the table. */
BOOLEAN MtRailPairInTable(ULONG VgpuUv, ULONG VsramUv);
/* TRUE if the voltage is one the table gives the rail (0 VGPU, 1 VSRAM). */
BOOLEAN MtRailInTable(ULONG Rail, ULONG Uv);

/* The stock rules the operating-point changes keep (gpufreq_mt6789.c):
 * VSRAM_GPU follows VGPU above 750 mV and stays at 750 mV below
 * (__gpufreq_get_vsram_by_vgpu); VSRAM_GPU is never below VGPU nor more
 * than MT_BUCK_DIFF_UV above it, also between the two writes of a step
 * (__gpufreq_set_springboard). */
#define MT_VSRAM_FLOOR_UV       750000u
#define MT_BUCK_DIFF_UV         200000u
ULONG MtVsramFor(ULONG VgpuUv);
/* The table against those rules and its own order: rows by falling
 * frequency, rails that never rise as the frequency falls, VSRAM_GPU by
 * MtVsramFor, each rate makeable with its post-divider (2 from 962 MHz
 * up, 4 below). */
BOOLEAN MtOppTableValid(void);
/* The voltage steps of a change, as the stock module's springboard table
 * (working rows Top..44): going up, the fastest row whose VSRAM_GPU is
 * within MT_BUCK_DIFF_UV of row Cur's VGPU; going down, the slowest row
 * whose VGPU is within it of row Cur's VSRAM_GPU. */
ULONG MtOppSpringUp(ULONG Cur, ULONG Top);
ULONG MtOppSpringDown(ULONG Cur, ULONG Top);
/* The stock settle time after a rail moves (__gpufreq_settle_time_vgpu
 * and _vsram, MT6358): 8 mV/us rising, 4 mV/us falling, plus 9 us for
 * VGPU (Rail 0) and 8 us for VSRAM_GPU (1). 0 when it does not move. */
ULONG MtSettleUs(ULONG Rail, ULONG FromUv, ULONG ToUv);
/* The stock power model (__gpufreq_get_dyn_pgpu): 977 mW at 1100 MHz and
 * 850 mV, scaled by f V^2 with the module's integer steps, in mW. */
ULONG MtOppPowerMw(ULONG Opp);
/* A cooling percentage as MSDN's DEVICE_PASSIVE_COOLING has it: 100 no
 * limit, 0 the lowest level, 50 the heat halfway between the two, a
 * threshold not to be exceeded. In mW between row 44's power and row
 * Top's, and the ceiling it gives: the fastest row within it. */
ULONG MtOppCapMw(ULONG Percent, ULONG Top);
ULONG MtOppCapPercent(ULONG Percent, ULONG Top);

/* ---- the governor ----
 * The stock one for this chip: GED's loading-based policy (ged_dvfs.c
 * ged_dvfs_policy, ged_kpi.c), as it runs without frame information,
 * which Windows does not give. Every MT_GOV_PERIOD_US the GPU's busy share
 * of the time since the last sample is taken (kbase's metrics on a job
 * manager GPU: busy while a job chain is on a slot); the load is the
 * time-weighted mean of the samples of the last MT_GOV_WINDOW_US. With the
 * margin at its default of 30, the up threshold is 70, the down threshold
 * of row i is 70 f(i+1) / f(i) but not below 20; a load of 95 or more
 * moves up three rows, 70 or more one, below 20 or at the down threshold
 * or below down one. Plain C, no WDK call. */
#define MT_GOV_PERIOD_US        2000u           /* GED_DEFAULT_SLIDE_STRIDE_SIZE ms */
#define MT_GOV_WINDOW_US        8000u           /* GED_DEFAULT_SLIDE_WINDOW_SIZE ms */
#define MT_GOV_HISTORY          64u             /* MAX_SLIDE_WINDOW_SIZE samples */
#define MT_GOV_MARGIN           30u             /* GED_DVFS_TIMER_BASED_DVFS_MARGIN */
#define MT_GOV_ULTRA_HIGH       95u
#define MT_GOV_ULTRA_LOW        20u
#define MT_GOV_ULTRA_HIGH_STEP  3u              /* DEFAULT_DVFS_STEP_MODE 0x103 */
#define MT_GOV_ULTRA_LOW_STEP   1u

typedef struct _MT_GOV {
    UCHAR Util[MT_GOV_HISTORY];                 /* busy percent of each sample */
    ULONG SpanUs[MT_GOV_HISTORY];               /* the time it covers */
    ULONG Taken;                                /* samples taken; the newest is at (Taken - 1) % MT_GOV_HISTORY */
} MT_GOV;

/* One sample: busy time out of Span, both in us. */
void MtGovSample(MT_GOV *G, ULONG64 BusyUs, ULONG64 SpanUs);
/* The window's load, 0..100. */
ULONG MtGovLoad(const MT_GOV *G);
/* The row the governor asks for from row Cur, kept within Ceiling (the
 * fastest allowed) and Floor (the slowest). Load gets the load used. */
ULONG MtGovDecide(const MT_GOV *G, ULONG Cur, ULONG Ceiling, ULONG Floor, ULONG *Load);

/* The GPU's busy time, as kbase counts it on a job manager GPU: from a job
 * chain's start on a slot to its end. Run and Idle come from one place at
 * a time (the driver's interrupt-synchronised job path); Busy from any
 * thread at any IRQL. Times in the caller's unit (the driver's performance
 * counter). */
typedef struct _MT_LOAD {
    volatile LONG Seq;          /* odd while Run or Idle changes the three below */
    BOOLEAN Running;            /* a chain runs, since Since */
    ULONG64 Since;
    ULONG64 Done;               /* busy time of the chains that ended */
} MT_LOAD;
void MtLoadRun(MT_LOAD *L, ULONG64 Now);
void MtLoadIdle(MT_LOAD *L, ULONG64 Now);
/* The busy time up to Now. FALSE if Run or Idle kept changing it for
 * MT_LOAD_TRIES reads: a writer this reader interrupted (one that ran
 * outside the interrupt's lock) cannot finish until it returns. */
#define MT_LOAD_TRIES           64u
BOOLEAN MtLoadBusy(MT_LOAD *L, ULONG64 Now, ULONG64 *Busy);

/* The switch, a DWORD in GPU0's Device Parameters, read at adapter start:
 * 0 (or not set) the fixed point, MT_OPP_FIXED, as before DVFS; 1 DVFS;
 * 2 the governor runs and its decisions are recorded, nothing is changed.
 * The default stays 0 until the tablet has shown DVFS working
 * (docs/MT6789-POWER.md). */
#define MT_DVFS_VALUE           L"Mt6789Dvfs"
#define MT_DVFS_OFF             0u
#define MT_DVFS_ON              1u
#define MT_DVFS_SHADOW          2u
/* The fastest row DVFS may use, a DWORD beside it: only ever lowers what
 * the chip's segment allows (MtOppTopFor); not set, the segment's. */
#define MT_DVFS_TOP_VALUE       L"Mt6789DvfsTop"

/* LK's devinfo: the efuse words LK copies at boot into /chosen
 * atag,devinfo, a count (220) and then the words, little endian, 884
 * bytes. The firmware republishes it unchanged, and GPU0's DVIN method
 * returns it (an empty buffer when there is none). The stock nvmem
 * provider (mtk-devinfo.c) reads cell offset R as word R / 4 of it, at
 * most 400 words.
 *
 * The chip's segment is the stock module's efuse_segment_cell, offset
 * 0x78: word 30, which LK fills with the low byte of efuse 0x11C10050.
 * 2 is MT6789T, whose table starts at row 0; any other value is MT6789,
 * from row MT_OPP_TOP. Without it MT_OPP_TOP: stock takes its engineering
 * segment then, row 0, which this chip may not run.
 *
 * Words 66, 67 and 68 are efuse 0x11C105C0, 0x5C4 and 0x5C8, the GPU's
 * PTPOD16 to 18 that the stock module's AVS reads (not applied here). */
#define MT_DEVINFO_MAX          400u    /* words, as the stock provider allows */
#define MT_DEVINFO_SEGMENT      30u     /* efuse_segment_cell, offset 0x78 */
#define MT_DEVINFO_PTPOD16      66u     /* 0x11C105C0; 67 and 68 follow */
#define MT_SEGMENT_MT6789T      2u
ULONG MtOppTopFor(BOOLEAN Read, ULONG Segment);
/* Word Index of a devinfo buffer: STATUS_SUCCESS, or STATUS_NOT_FOUND for
 * an empty buffer, or STATUS_INVALID_PARAMETER when the count, the length
 * or Index do not fit. */
NTSTATUS MtDevinfoWord(const UCHAR *Buf, ULONG Len, ULONG Index, ULONG *Value);

/* MT_STEP_DVFS_START's V2: where the fastest row came from. */
#define MT_TOP_NO_DEVINFO       0u      /* no DVIN, or an empty buffer: MT_OPP_TOP */
#define MT_TOP_SEGMENT          1u      /* the segment, bits 15..8 the word's low byte */
#define MT_TOP_DEVINFO_BAD      2u      /* DVIN failed or its buffer is malformed: MT_OPP_TOP */
#define MT_TOP_UNSET            0xFFu   /* no Mt6789DvfsTop registry cap */
#define MT_TOP_SOURCE(Kind, Segment, Setting)                                                       \
    ((Kind) | ((Segment) & 0xFFu) << 8 | ((Setting) >= MT_OPP_COUNT ? MT_TOP_UNSET : (Setting)) << 24)
/* The fastest row from GPU0's DVIN answer (St, and the buffer Buf, Len
 * when St is a success) and the Mt6789DvfsTop setting (MT_OPP_COUNT or
 * more: not set), which can only lower it. *Source: MT_TOP_SOURCE;
 * *Why: the status DVFS_START records. */
ULONG MtDvfsTopFrom(NTSTATUS St, const UCHAR *Buf, ULONG Len, ULONG Setting, ULONG *Source, NTSTATUS *Why);

/* ---- the GPU as the firmware left it ----
 * Mu-Silicium's GpuPowerDxe turns the GPU on at MT_OPP_FIXED and, last,
 * writes down what it then measured: a record of 96 bytes, little endian,
 * in the board handoff page, which GPU0's GPHD method returns. Uv gets
 * VGPU and VSRAM_GPU in microvolts when the record is whole, the GPU
 * answered with its ID, and both rails were read and on; else FALSE and
 * zeros. */
#define MT_FWGPU_BYTES          0x60u
BOOLEAN MtFwGpuRails(const UCHAR *Buf, ULONG Len, ULONG Uv[2]);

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

#define MT_STEP_BEGIN           0x8000u         /* ORed in: before a step that can hang; when it is on disk: MT_REC */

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
#define MT_STEP_ACP_OFF         0x3Cu           /* after MFGTOP_DCM; 0x2F was the last number free up here */
#define MT_STEP_ON_DONE         0x2Fu
#define MT_STEP_TAKE_OVER       0x3Du           /* found on as this driver leaves it: kept, from BG3D_ON on */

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

/* 0xD0..0xDF: the operating point (MtPowerSetOpp, the governor, the cap).
 * Not steps of the sequences: no BEGIN, nothing the start guard scans. */
#define MT_STEP_DVFS_START      0xD0u           /* what the switch asked and what runs */
#define MT_STEP_OPP             0xD1u           /* one change, done or failed */
#define MT_STEP_OPP_REFUSED     0xD2u           /* a change asked for and not made */
#define MT_STEP_OPP_CAP         0xD3u           /* the thermal cap moved */
#define MT_STEP_OPP_SUMMARY     0xD4u           /* a minute of the governor */
#define MT_STEP_DVFS_STOP       0xD5u

/* MT_STEP_OPP's V0 bits 31..24: the part of the change that failed. */
#define MT_OPP_PART_NONE        0u
#define MT_OPP_PART_STATE       1u      /* the rails or MFGPLL were not at the row the driver had */
#define MT_OPP_PART_VOLT        2u      /* a selector write, or its readback */
#define MT_OPP_PART_POSDIV      3u      /* MFGPLL's post-divider */
#define MT_OPP_PART_HOP         4u      /* the frequency hop */
#define MT_OPP_PART_RATE        5u      /* MFGPLL not at the new rate after it */

/* TRUE for an entry that has to reach the disk, not only the registry: a
 * BEGIN, a failure, and the end of each sequence (the power sequences, the
 * GPU's start and stop, a driver start and stop, the guard and the
 * probation's count), so that a record whose newest sequence entry on disk
 * is a BEGIN means a hang there, not a crash elsewhere before the hive's own
 * lazy flush. The results of the display's first reads go with the next
 * BEGIN or START_DONE: a hang up to there counts too. When it gets there:
 * MT_REC. */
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
 * reach a step of the sequences leaves the guard as it was.
 *
 * A hang speaks for the build that hung: a start of another build, both
 * numbers known, goes on (MT_GUARD_OTHER), and is refused only for a hang
 * of its own. */

#define MT_GUARD_VALUE          L"Mt6789GuardOverride"

/* The steps of the power sequences (0x20..0x41, the lease's Enter and
 * Leave around them), of the GPU's own start and stop (maligpu.h,
 * 0x50..0x60), of its runtime power (RPM_OFF, RPM_ON) and the display's
 * first reads (SCAN_MODE, PANEL_PWM, PANEL_DSI): a BEGIN entry of one marks
 * a step that can hang the SoC, any other entry of one says the sequence
 * came back that far. */
BOOLEAN MtStepInSequence(ULONG Step);

typedef struct _MT_GUARD {
    BOOLEAN Hung;               /* a step hung: the newest sequence entry is a BEGIN, or a GUARD that refused */
    ULONG Step;                 /* that step, without MT_STEP_BEGIN; else the newest that came back; 0 none */
    ULONG Seq;                  /* its entry's Seq */
    ULONG Who;                  /* its entry's Writer | Session << 8 */
    ULONG Build;                /* the maliwddm build that hung (START's V[0]); 0 not known */
} MT_GUARD;

/* The ring as read back, before this start appends to it. Entries being
 * written when the value was saved (Seq 0) are passed over; so are GUARD
 * entries that let a start go on, and those the probation refused. */
void MtGuardScan(const UCHAR *Buf, MT_GUARD *G);

/* GUARD's V[3]; V[0] to V[2] are MT_GUARD's Step, Seq and Who, with Build
 * in bits 31..16 of V[2]. */
#define MT_GUARD_GO             0u      /* nothing hung: the start goes on */
#define MT_GUARD_REFUSED        1u      /* a step hung, no override: the start fails */
#define MT_GUARD_OVERRIDE       2u      /* a step hung, the override was 1 and is deleted: one try */
#define MT_GUARD_UNCLEARED      3u      /* a step hung, the override could not be deleted: the start fails */
#define MT_GUARD_STALE          4u      /* nothing hung; an override that was 1 is deleted */
#define MT_GUARD_PROBATION      5u      /* nothing hung; the probation refuses: the start fails */
#define MT_GUARD_OTHER          6u      /* a step hung in another build's start: this one goes on */

/* What a refused start fails with. */
#define MT_GUARD_STATUS         STATUS_DEVICE_HARDWARE_ERROR

/* ---- the probation ----
 * A start that goes through but leaves the panel dark hangs no step, so
 * the guard has nothing to go by, and the driver would start the same way
 * at every boot. For a driver's first starts, the device-round scripts set
 * Mt6789Probation = N (REG_DWORD, 1 or more) under its service Parameters
 * key. While it is there, every start that found its resources counts
 * itself in Mt6789ProbationBoots there, on disk before anything of the
 * GPU's power or the display, and the start that makes the count N (or
 * cannot write it) fails the way a refused one does. With N = 3, the third
 * start comes up on the basic display driver. The count is one build's
 * (Mt6789ProbationBuild): another build counts from 1. The scripts delete
 * the values once the screen has been seen to work. Nothing of a
 * probation's refusal is carried: without the values, the next start goes
 * on. */

#define MT_PROBATION_VALUE      L"Mt6789Probation"
#define MT_PROBATION_BOOTS      L"Mt6789ProbationBoots"
#define MT_PROBATION_BUILD      L"Mt6789ProbationBuild"

typedef struct _MT_PROBATION {
    BOOLEAN Set;                /* Mt6789Probation is there, 1 or more */
    ULONG Limit;                /* its value */
    ULONG Boots;                /* this start's count: the one read, plus one; 1 for another build's */
    NTSTATUS Written;           /* writing that count, flushed */
} MT_PROBATION;

typedef struct _MT_GUARD_IO {
    void *Ctx;
    /* The override's value; FALSE when it is not there. */
    BOOLEAN (*Read)(void *Ctx, ULONG *Value);
    /* Delete it, on disk before returning. */
    NTSTATUS (*Clear)(void *Ctx);
    /* Mt6789Probation, Mt6789ProbationBoots and Mt6789ProbationBuild; FALSE
     * when the first is not there, 0 for one of the others that is not. */
    BOOLEAN (*ProbRead)(void *Ctx, ULONG *Limit, ULONG *Boots, ULONG *Build);
    /* Mt6789ProbationBoots = Boots and Mt6789ProbationBuild = Build, on
     * disk before returning. */
    NTSTATUS (*ProbWrite)(void *Ctx, ULONG Boots, ULONG Build);
} MT_GUARD_IO;

/* This start's count, while the probation is set: read, one more, written
 * and flushed. Build: this driver's, 0 unknown (counted as a build of its
 * own). Io NULL, or a limit of 0: not set, nothing written. */
void MtProbationCount(const MT_GUARD_IO *Io, ULONG Build, MT_PROBATION *P);
/* The probation refuses this start: the count reached the limit, or it
 * could not be written. */
BOOLEAN MtProbationRefuses(const MT_PROBATION *P);

/* The verdict for this start: STATUS_SUCCESS to go on, MT_GUARD_STATUS to
 * fail. V gets the GUARD entry's values. Io NULL: no override can be set.
 * Only a value of exactly 1 is an override; it is deleted when it is used,
 * and also when this start goes on without it, so none is left set for a
 * later hang. Build: this driver's, 0 unknown. Probation:
 * MtProbationRefuses for this start. A start the probation refuses neither
 * uses nor deletes an override; when a step hung, its verdict is
 * MT_GUARD_REFUSED, which carries the step on as always. */
NTSTATUS MtGuardDecide(const MT_GUARD *G, ULONG Build, const MT_GUARD_IO *Io, BOOLEAN Probation, ULONG V[4]);

/* A start's guard, in order: the probation's count, on disk first, and
 * its PROBATION entry (V[0] the count, V[1] the limit, V[2] the build; the
 * status that of the write); then the verdict and its GUARD entry. Both go
 * through Rec, as an MT_IO's record function. *Trial: this start is a try,
 * under a probation or after a hang, so it records step by step (MT_REC).
 * Returns the verdict's status. */
NTSTATUS MtGuardRun(const MT_GUARD *G, ULONG Build, const MT_GUARD_IO *Io,
                    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D),
                    void *RecCtx, BOOLEAN *Trial);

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
#define MT_STEP_PANEL_ULPS      0x93u
#define MT_STEP_PANEL_PREPARE   0x94u
#define MT_STEP_PANEL_POWER     0x95u
#define MT_STEP_PANEL_TIMING    0x96u
#define MT_STEP_PANEL_ACPI      0x97u           /* before display ownership: eight panel connections and PNLG */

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
#define MT_STEP_SCAN_FLIP       0xB0u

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
    /* MFGPLL's PCW to Pcw by frequency hopping (FHCTL), the post-divider
     * and the PLL's lock left as they are; STATUS_SUCCESS once MFGPLL_CON1
     * holds Pcw. The stock kernel has the MCUPM do it (clk-fhctl-mcupm.c);
     * on Windows it is the SoC power driver's, and NULL until its lease
     * offers it (docs/MT6789-POWER.md, "What the lease needs"). */
    NTSTATUS (*Hop)(void *Ctx, ULONG Pcw);
} MT_IO;

typedef struct _MT_POWER {
    MT_IO Io;
    BOOLEAN On;                 /* MtPowerOn completed; MtPowerOff has not run since */
    BOOLEAN Uncertain;          /* an off sequence stopped where going on could hang the SoC */
    ULONG Hz;                   /* the GPU clock while On, else 0 */
    ULONG FailStep;             /* the step of the last failure, 0 none */
    NTSTATUS IoErr;             /* the first failed access of the step running */
    /* The operating point. Opp is the row the GPU runs at while On and,
     * with OppKept, the one the next MtPowerOn starts at (the stock driver
     * comes back at the last row it committed); without OppKept power-on
     * takes MT_OPP_FIXED. */
    ULONG Opp;
    BOOLEAN OppKept;
    BOOLEAN OppFault;           /* a change failed: none is made again until the next start */
    BOOLEAN OppQuiet;           /* the caller's: a change that succeeds is not recorded */
    ULONG OppPart;              /* MT_OPP_PART_* of the last failure */
    ULONG OppChanges;           /* changes made since the start */
    /* Off with both rails left on, at row RailsRow (MtPowerOff's KeepRails). */
    BOOLEAN Rails;
    ULONG RailsRow;
    /* The caller's, before the first MtPowerOn: MtFwGpuRails. Zeros, or
     * once this driver has turned the GPU off, nothing is known of them. */
    ULONG FwUv[2];
} MT_POWER;

/* Both run with the MFG power lease entered, at PASSIVE_LEVEL.
 *
 * MtPowerOn: a survey of the registers and the rails. A GPU found on just
 * as this function leaves it, which is how the firmware hands it over, is
 * taken over as the kernel takes a rail that is already on (regulator
 * core.c): with the rails confirmed by the PMIC or, while the PMIC's route
 * is not open yet, by FwUv, only the steps from the BG3D gate on run.
 * Anything else found on is turned off first (MtPowerOff's sequence). Then
 * the stock order at MT_OPP_FIXED: rail selects, VGPU, VSRAM_GPU, MFG0,
 * MFG1 and its bus protection, the mfg_ref gate, MFG2, MFG3, MFGPLL, the
 * mfg_pll_sel mux, the BG3D gate, MFG_TOP, the coherency port. After an
 * MtPowerOff that kept the rails at this row the PMIC is not asked at all.
 * A step that fails is recorded and everything is turned off again before
 * its status is returned.
 *
 * MtPowerOff: from whatever state the registers show, the reverse. It goes
 * on past a gate, mux, PLL or rail step that fails (a rail stays on if the
 * one above it did), and stops where going on could hang the SoC's bus:
 * MFG_TOP's bus not idling, bus protection not taking, a power domain not
 * going off. Then Uncertain is set and the caller gives the lease up as
 * poisoned. KeepRails, between uses: both rails stay on at their voltages
 * when all above them went off, as Linux's panfrost keeps them on this SoC
 * (GPU_PM_SUPPLIES_FIRST: "keep them enabled while the driver is bound").
 * Returns the first failure. */
NTSTATUS MtPowerOn(MT_POWER *P);
NTSTATUS MtPowerOff(MT_POWER *P, BOOLEAN KeepRails);

/* PASSIVE_LEVEL, with the lease entered if the GPU is On: from row P->Opp
 * to row Target, as the stock __gpufreq_generic_commit_gpu. Going up the
 * rails first, in springboard steps (VSRAM_GPU then VGPU in each), then
 * the frequency; going down the frequency first, then the rails (VGPU then
 * VSRAM_GPU). Each step waits the stock settle time and reads the rails
 * back. The frequency moves by Io.Hop; where the post-divider changes
 * (rows 10 and 11) it is written as stock does, after the hop going up and
 * before it going down, so the clock never passes the faster of the two
 * rows on the way. Before anything is written the PLL and the selectors
 * are read: they have to be at row P->Opp.
 *
 * With the GPU off nothing is touched: the row is kept for the next
 * MtPowerOn. Refused, with nothing touched (MT_STEP_OPP_REFUSED): a Target
 * outside Top..MT_OPP_FIXED (STATUS_INVALID_PARAMETER), Uncertain or an
 * earlier change failed (STATUS_INVALID_DEVICE_STATE), the GPU on and no
 * Io.Hop (STATUS_NOT_SUPPORTED). A failure stops the change where it is: by
 * the order above the rails then still hold at least what the clock running
 * needs, and VSRAM_GPU is within MT_BUCK_DIFF_UV above VGPU. OppFault is
 * set, OppKept cleared (the next power-on is at MT_OPP_FIXED), and the
 * record says which part failed and where the PLL and the rails are. */
NTSTATUS MtPowerSetOpp(MT_POWER *P, ULONG Target, ULONG Top);

/* ---- DVFS: the governor, the cap and the switch around MtPowerSetOpp ----
 * Plain C over MT_POWER, its record included; the Windows side (mt6789_host.c)
 * adds the timer, the thread, the lease and the lock. */
#define MT_DVFS_REC_FIRST       32u     /* changes and caps recorded one by one per start */
#define MT_DVFS_REFUSED_FIRST   4u      /* refusals recorded one by one per start */
#define MT_DVFS_SUMMARY_MS      60000u  /* at most one MT_STEP_OPP_SUMMARY a minute */

typedef struct _MT_DVFS {
    ULONG Asked;                /* the switch as read */
    ULONG Mode;                 /* MT_DVFS_* in effect */
    ULONG Top;                  /* the fastest row */
    ULONG Cap;                  /* the thermal ceiling, Top..MT_OPP_FIXED */
    ULONG CapPercent;
    volatile ULONG Shadow;      /* MT_DVFS_SHADOW: the row the governor is at */
    MT_GOV Gov;                 /* MtDvfsTick's own */
    volatile LONG LoadSum;      /* MtDvfsTick's loads since the last summary */
    volatile LONG Samples;
    ULONG Changes, Refused, Failed, Caps;       /* since the start */
    ULONG Written, CapsWritten;                 /* of those, recorded one by one */
    BOOLEAN PeriodOpen;
    ULONG PeriodChanges, PeriodFast, PeriodSlow, PeriodStartMs;
} MT_DVFS;

/* The switch, the fastest row and whether Io.Hop exists: the mode in
 * effect (MT_DVFS_ON without a hop runs as MT_DVFS_SHADOW), recorded
 * (MT_STEP_DVFS_START, with the caller's Source, MT_TOP_SOURCE: where Top
 * came from, and Why, MtDvfsTopFrom's status). A table that fails
 * MtOppTableValid turns DVFS off. */
void MtDvfsStart(MT_DVFS *D, MT_POWER *P, ULONG Asked, ULONG Top, ULONG Source, NTSTATUS Why);
/* set_opp: row Level, kept within the cap (MT_DVFS_ON: MtPowerSetOpp, so
 * with the lease entered if the GPU is on; MT_DVFS_SHADOW: only noted).
 * Refused outside Top..MT_OPP_FIXED, with DVFS off, or after a failed
 * change; a failed change turns DVFS off until the next start. */
NTSTATUS MtDvfsSetOpp(MT_DVFS *D, MT_POWER *P, ULONG Level);
/* current_opp: the row the GPU runs at, or starts at when it is off. */
ULONG MtDvfsCurrent(const MT_DVFS *D, const MT_POWER *P);
/* cap: Windows' passive cooling percentage (100 none) as a ceiling by the
 * stock power model, recorded when the ceiling moves; a faster row is left
 * at once. */
NTSTATUS MtDvfsCap(MT_DVFS *D, MT_POWER *P, ULONG Percent);
/* The governor's sample, any IRQL, from one caller at a time: the row it
 * asks for from row Cur (the same row when there is nothing to change). */
ULONG MtDvfsTick(MT_DVFS *D, ULONG Cur, ULONG64 BusyUs, ULONG64 SpanUs);
/* MT_STEP_OPP_SUMMARY when MT_DVFS_SUMMARY_MS have passed since the last
 * (or Force) and something happened. NowMs is any millisecond clock. */
void MtDvfsSummary(MT_DVFS *D, MT_POWER *P, ULONG NowMs, BOOLEAN Force);
void MtDvfsStop(MT_DVFS *D, MT_POWER *P);

/* ---- the Windows side (mt6789_host.c) ---- */
#ifndef MT6789_NO_HOST

#include "MfgPowerInterface.h"

/* SPM0's MFG power interface, version 2: version 1 and the one operation
 * DVFS needs that the lease's register access cannot do safely
 * (docs/MT6789-POWER.md, "What SPM0 has to add"). Defined here, with the
 * GUID and layout asked of MtkSpm, until MfgPowerInterface.h carries it.
 *
 * MfgPllHop: inside Enter and Leave, MFGPLL running. MFGPLL's PCW to Pcw
 * by frequency hopping (no relock, no mux change, the post-divider and
 * MFGPLL_CON0 left alone), returning once MFGPLL_CON1's PCW reads Pcw.
 * STATUS_INVALID_PARAMETER for a Pcw whose VCO, at the post-divider in
 * MFGPLL_CON1, is outside 1.5 to 3.8 GHz. */
#ifndef MTK_MFG_POWER_INTERFACE_VERSION_2
static const GUID GUID_MTK_MFG_POWER_INTERFACE_V2 =
    {0x1feeb8e3,0x7008,0x4350,{0x9f,0x81,0x7d,0xbe,0x63,0xe1,0xd9,0xa9}};
#define MTK_MFG_POWER_INTERFACE_VERSION_2 2U
typedef struct {
    MTK_MFG_POWER_INTERFACE V1;
    NTSTATUS (NTAPI *MfgPllHop)(PVOID Context,ULONGLONG Token,ULONG Pcw);
} MTK_MFG_POWER_INTERFACE_V2;
#endif

/* When an entry goes to the registry. A flush (ZwFlushKey) writes the whole
 * hive and returns when that is on the disk, tens of ms and up to seconds on
 * the tablet's card, so nobody else may be made to wait for one:
 *
 *   - around a power sequence the ring stays in memory (MtRecBegin): its
 *     BEGIN is on disk before SPM0's lease is entered, the rest is written
 *     once after it is left, and nothing in between, so no half of a
 *     sequence reaches the disk either;
 *   - on Trial (a probation, a try after a hang) a start and a stop instead
 *     flush every BEGIN before its step, which then names the step;
 *   - once the start is done (Lazy) the work item writes: dxgkrnl's power
 *     calls "must not cause long delays" (Microsoft Learn, "Passing Power
 *     IRPs"). A BEGIN then waits for its end, so a hang in SetPowerState,
 *     which the next boot does not repeat, may leave none. */
typedef struct _MT_REC {
    PUCHAR Buf;                 /* MT_REC_BYTES, non-paged */
    PUCHAR Copy;                /* what is written to the registry, paged */
    PDEVICE_OBJECT Pdo;
    PIO_WORKITEM Item;          /* writes for DISPATCH_LEVEL, and with Lazy for everyone */
    EX_RUNDOWN_REF Work;        /* held while it is queued or runs */
    KMUTEX Lock;                /* one write at a time */
    volatile LONG Queued;       /* the work item is queued */
    volatile LONG Pending;      /* appended above DISPATCH_LEVEL: MtRecKick queues it */
    volatile LONG Due;          /* an entry not yet written asks for the disk (MtRecHard) */
    volatile LONG Flushed;      /* Next at the last write to the registry */
    volatile LONG Held;         /* odd between MtRecBegin and MtRecEnd */
    PKTHREAD Holder;            /* whose sequence it is */
    BOOLEAN Lazy, Trial;
    UCHAR Writer;
    ULONG Build;                /* the caller's, after MtRecOpen: this driver's build, 0 unknown */
    MT_GUARD Guard;             /* MtGuardScan of the ring as read back */
    /* While set, this thread's entries that succeeded, made at
     * PASSIVE_LEVEL, and with Mute those that failed too, are left out (and
     * counted): maliwddm's runtime power after the first transitions of a
     * start, which would otherwise fill the ring and flush the hive at
     * every one (docs/MT6789-RUNTIME-POWER.md). */
    PKTHREAD Quiet;
    BOOLEAN Mute;
    volatile LONG Quieted;
} MT_REC;

/* PASSIVE_LEVEL. Reads the ring back from the registry and begins this
 * start's session. IoObject is a driver or device object for the work
 * item. Without memory nothing is recorded and nothing fails. */
void MtRecOpen(MT_REC *R, PDEVICE_OBJECT Pdo, PVOID IoObject, UCHAR Writer);
/* Any IRQL. Written to the registry at once at PASSIVE_LEVEL (and to disk
 * for MtRecHard's), from the work item at DISPATCH_LEVEL or with Lazy, and
 * after MtRecKick above that. */
void MtRecPut(MT_REC *R, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
/* PASSIVE_LEVEL, one sequence at a time. Step's BEGIN entry, and from here
 * the ring in memory until MtRecEnd. The BEGIN is on disk before this
 * returns, but with Lazy only if Wait allows that. FALSE when there is
 * nothing for MtRecEnd to end: this thread is inside a sequence already, or
 * this one goes to disk step by step. */
BOOLEAN MtRecBegin(MT_REC *R, ULONG Step, BOOLEAN Wait, ULONG A, ULONG B);
void MtRecEnd(MT_REC *R);
/* The same as an MK_GPU or MT_IO record function: Owner is the MT_REC. */
void MtRecHook(void *Owner, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
/* DISPATCH_LEVEL or below: writes what was appended above it. */
void MtRecKick(MT_REC *R);
/* PASSIVE_LEVEL: the last write and flush; the work item is done after. */
void MtRecClose(MT_REC *R);
/* PASSIVE_LEVEL, right after MtRecOpen and before anything of the GPU's
 * power or the display: the start guard (MtGuardRun) with the override
 * and the probation read from, and written in, the key Params (the
 * service's Parameters key, a full registry path; NULL or empty for none),
 * for R->Build. Sets R->Trial. The GUARD entry is written and flushed.
 * STATUS_SUCCESS to go on, MT_GUARD_STATUS to fail the start. */
NTSTATUS MtGuardStart(MT_REC *R, PUNICODE_STRING Params);

#define MT_DVFS_ENTER_FAILS     8u      /* Enter refused this many times in a row: DVFS off */

typedef struct _MT_HOST {
    MT_REC *Rec;
    PFILE_OBJECT SpmFile;       /* SPM0, open while the lease is held */
    MTK_MFG_POWER_INTERFACE Spm;
    /* Version 2's (NULL with version 1): the hop */
    NTSTATUS (NTAPI *SpmHop)(PVOID Context, ULONGLONG Token, ULONG Pcw);
    BOOLEAN SpmHave;            /* the interface is referenced */
    BOOLEAN Leased;             /* Token is ours */
    BOOLEAN Poisoned;           /* left with Quarantine: not released */
    ULONGLONG Token;
    volatile ULONG *MfgTop;     /* mapped */
    MT_POWER Power;
    /* One at a time: the power sequences, the operating point's changes,
     * the cap. A KMUTEX: the lease needs PASSIVE_LEVEL inside it. */
    KMUTEX Gate;
    /* DVFS (maliwddm only; MtHostDvfsStart). The governor samples MT_LOAD
     * on a high-resolution timer at DISPATCH_LEVEL and hands the row it
     * wants to the worker thread, which makes the change at PASSIVE_LEVEL. */
    MT_DVFS Dvfs;
    MT_LOAD Load;               /* the job path's: MtLoadRun and MtLoadIdle */
    BOOLEAN DvfsStarted;
    PEX_TIMER Timer;
    PKTHREAD Worker;
    KEVENT Wake;
    volatile LONG End;          /* the worker returns */
    volatile LONG Live;         /* the GPU on and the timer in use */
    volatile LONG Parked;       /* stopped at idle: MtHostDvfsWake arms it again */
    volatile LONG Ticking;      /* a tick runs */
    volatile LONG Rebase;       /* the next tick starts a new span */
    volatile LONG Want;         /* the row the governor asked for, -1 none */
    ULONG EnterFails;
    ULONG64 LastBusy, LastNow, QpcHz;
} MT_HOST;

/* PASSIVE_LEVEL. Maps MFG_TOP, finds the SoC power driver by its device
 * interface, queries the MFG power interface (version 2, else 1) and takes
 * the lease. On failure nothing is held. */
NTSTATUS MtHostAttach(MT_HOST *H, MT_REC *Rec, PHYSICAL_ADDRESS MfgTop);
/* PASSIVE_LEVEL. DVFS stopped, the lease given back (kept if poisoned),
 * the interface, SPM0 and the mapping let go. The GPU is powered off first
 * if it, or its rails, are on. */
void MtHostDetach(MT_HOST *H);
/* PASSIVE_LEVEL. MtPowerOn and MtPowerOff inside the lease; with DVFS the
 * governor's timer runs while the GPU is on. Idle: off between uses, the
 * rails kept. */
NTSTATUS MtHostPowerOn(MT_HOST *H);
NTSTATUS MtHostPowerOff(MT_HOST *H);
NTSTATUS MtHostPowerIdle(MT_HOST *H);

/* PASSIVE_LEVEL, after MtHostAttach, once: DVFS as Asked (MT_DVFS_*, the
 * Mt6789Dvfs setting), from the fastest row the chip's segment allows,
 * read from the devinfo GPU0's DVIN gave (MtDvfsTopFrom: its status St,
 * and Buf, Len), or TopSetting if that is slower (MT_OPP_COUNT or more:
 * not set). Recorded (MT_STEP_DVFS_START). The timer and the worker exist
 * only while DVFS or its shadow runs. */
void MtHostDvfsStart(MT_HOST *H, ULONG Asked, ULONG TopSetting, NTSTATUS St, const UCHAR *Buf, ULONG Len);
/* The operating point's entry points for the rest of the driver (thermal,
 * runtime power), all usable from a PASSIVE_LEVEL worker that may itself
 * be inside MtHostPowerOn or MtHostPowerOff on the same thread:
 * set_opp, PASSIVE_LEVEL: row Level (MtDvfsSetOpp), the lease entered if
 * the GPU is on; */
NTSTATUS MtHostSetOpp(MT_HOST *H, ULONG Level);
/* current_opp, any IRQL: the row the GPU runs at, or starts at; */
ULONG MtHostCurrentOpp(MT_HOST *H);
/* cap, PASSIVE_LEVEL: Windows' passive cooling percentage (100 none),
 * MtDvfsCap. */
NTSTATUS MtHostSetCap(MT_HOST *H, ULONG Percent);
/* DISPATCH_LEVEL or below, after work was queued for the GPU: the timer
 * again if it stopped at idle. */
void MtHostDvfsWake(MT_HOST *H);

#endif /* MT6789_NO_HOST */
