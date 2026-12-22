// SPDX-License-Identifier: GPL-2.0
/*
 * mtkvcu: the kernel side of /dev/vcu for the MT6789's video codec on
 * Windows (docs/MT6789-VIDEO.md). The stock codec daemon runs in the
 * codec service (vcodec/host) and talks to this driver as it talks to
 * mtk_vcu on Android.
 *
 * It does the IPI contract (vcu_core.c, the same code the host tests
 * run), takes the daemon's shared memory, keeps the record, and checks the
 * ACPI resources. MtkSpm supplies an exclusive codec power lease. DISP
 * is checked independently of any decoder or encoder transaction. Codec
 * mappings require a powered block, a voltage vote and live DMA ownership.
 *
 * It also owns the multimedia IOMMU and the SMI larbs (mmu_core.c, the
 * same code tests/mtkvcu-host runs), which sit in the DISP domain, not the
 * codecs': it takes the IOMMU when the firmware left no table in use, and
 * leases the display a window of it (MtkMmIommuInterface.h). Verify DISP
 * through the provider on the initial snapshot and at each D0 entry.
 *
 * At each start it evaluates VCU0's DVIN, LK's devinfo as the firmware
 * republishes it (vcu_devinfo.h), and gives it to the service, which
 * serves it to the stock files as their device tree property.
 *
 * Decode requests come from maliwddm in decode sessions, kernel-mode opens
 * of MTK_VDEC_INTERFACE_GUID (video/mtk/mtk_vdec_kmd.h). OPEN requires
 * an actual decoder acknowledgement and valid VSI. Frame execution is
 * separate from session control.
 */
#include <ntifs.h>
#include <wdf.h>
#include <acpiioct.h>
#include "vcu_core.h"
#include "vdec_core.h"
#include "venc_core.h"
#include "codec_power.h"
#include "codec_interrupt.h"
#include "gce_hw.h"
#include "mmu_core.h"
#include "vcu_devinfo.h"
#include "vdec_mmio.h"
#include "mtkvcu_ioctl.h"
#include "MtkMmIommuInterface.h"
#include "VcodecPowerInterface.h"
#include "../../video/mtk/mtk_vdec_kmd.h"
#include "../../video/mtk/mtk_venc_kmd.h"
#include "../../vcodec/include/vcu_uapi.h"

C_ASSERT(MTK_VDEC_CODEC_H264 == VDEC_H264 &&
	 MTK_VDEC_CODEC_HEVC == VDEC_H265 &&
	 MTK_VDEC_CODEC_VP9 == VDEC_VP9);
C_ASSERT(MTK_VDEC_RES_CHANGE == VDEC_RES_CHANGE &&
	 MTK_VDEC_HW_NOT_SUPPORT == VDEC_HW_NOT_SUPPORT &&
	 MTK_VDEC_NEED_SEQ_HEADER == VDEC_NEED_SEQ_HEADER &&
	 MTK_VDEC_NEED_MORE_OUTPUT_BUF == VDEC_NEED_MORE_OUTPUT_BUF &&
	 MTK_VDEC_OUTPUT_NOT_GENERATED == VDEC_OUTPUT_NOT_GENERATED);

#define TAG 'uCtM'

static const GUID GUID_DEVINTERFACE_MTKVCU = MTKVCU_INTERFACE_GUID_INIT;
static UNICODE_STRING IommuRef = RTL_CONSTANT_STRING(L"\\" MTK_MM_IOMMU_REFERENCE);
static const GUID GUID_DEVINTERFACE_MTK_VDEC = MTK_VDEC_INTERFACE_GUID_INIT;
static UNICODE_STRING VdecRef = RTL_CONSTANT_STRING(L"\\" MTK_VDEC_REFERENCE);
static const GUID GUID_DEVINTERFACE_MTK_VENC = MTK_VENC_INTERFACE_GUID_INIT;
static UNICODE_STRING VencRef = RTL_CONSTANT_STRING(L"\\" MTK_VENC_REFERENCE);

/* The ranges of VCU0's _CRS (docs/MT6789-VIDEO.md section 6). */
static const struct {
	ULONGLONG pa;
	ULONG len;
} known_ranges[] = {
	{ 0x16000000, 0x40000 },	/* VDEC and larb4 */
	{ 0x16080000, 0x2000 },		/* VDEC_FMT */
	{ 0x17010000, 0x1000 },		/* larb7 */
	{ 0x17020000, 0x10000 },	/* VENC_SYS */
	{ 0x17820000, 0x20000 },	/* VENC core */
	{ 0x14002000, 0x1000 },		/* SMI common */
	{ 0x14016000, 0x5000 },		/* MM IOMMU */
	{ 0x10228000, 0x4000 },		/* GCE */
	{ 0x14003000, 0x1000 },		/* larb0 (OVL0) */
	{ 0x14004000, 0x1000 },		/* larb1 (OVL0_2L) */
	{ 0x17000000, 0x1000 },		/* VENC_CLK clock gates */
};
#define NRANGES (sizeof(known_ranges) / sizeof(known_ranges[0]))
#define R_VDEC 0
#define R_LARB7 2
#define R_VENC_SYS 3
#define R_SMI 5
#define R_IOMMU 6
#define R_GCE 7
#define R_LARB0 8
#define R_LARB1 9
#define R_VENC_GATE 10
#define R_REQUIRED ((1u << R_VENC_GATE) - 1)
#define VDEC_LARB_OFFSET 0x2e000u
#define VDEC_GATE_OFFSET 0x2f000u
#define VDEC_MISC_OFFSET 0x25000u
#define VDEC_GSIV 490u
#define VENC_GSIV 374u
#define VCU_REGISTER_BYTES 0x1000u
C_ASSERT(VCU_VDEC_MMIO_PAGE_BYTES == VCU_REGISTER_BYTES);
#define DISPLAY_PORTS_CLOSED ((LONG)MINLONG)
C_ASSERT(NRANGES == R_VENC_GATE + 1);
#define IOMMU_GSIV 335

/* The IOMMU's tables: one physically contiguous, write-combined block,
 * below 4 GiB, holding the 64 KiB first level on a
 * 64 KiB boundary, the pool of second levels and the page faulting
 * accesses go to. The pool covers the display, up to 64 MiB of its
 * framebuffer and the two codec IOVA windows at the same time. */
#define L2_POOL ((MMU_DISP_WINDOW + MMU_CODEC_BYTES + MMU_VDEC_BYTES) / MMU_SECTION + 64u)
#define TABLE_BYTES (0x10000u + MMU_L1_BYTES + L2_POOL * MMU_L2_BYTES + 0x1000u)

/* The record: docs/MT6789-RECORD.md's layout, writer 'V'. */
#define REC_MAGIC 0x47523754u
#define REC_ENTRIES 511
#define REC_BEGIN 0x8000
enum {
	VCU_START = 0xE0,
	VCU_SPM_LEASE = 0xE1,
	VCU_IOMMU = 0xE4,
	VCU_SERVICE = 0xE5,
	VCU_HELLO = 0xE6,
	VCU_GCE = 0xEE,
	VCU_IRQ = 0xE8,
	VCU_MAP = 0xE9,
	VCU_LEASE = 0xEA,
	VCU_DEVINFO = 0xEB,
	VCU_DECODE = 0xEC,
	VCU_CODEC_POWER = 0xED,
	VCU_STOP = 0xEF,
};

/* VCU_IOMMU's events (V[0] bits 7:0; bit 8: DISP taken to be on) */
enum {
	IO_EV_BOOT = 0,		/* PT_BASE, CTRL, INT_CONTROL0 | INT_MAIN_CONTROL << 16 */
	IO_EV_BOOT_PORTS = 1,	/* larb0 ports 1 | 2 << 16, larb1 ports 0 | 1 << 16, FAULT_ST1 */
	IO_EV_TAKEN = 2,	/* PT_BASE written, PT_BASE read back, second levels */
	IO_EV_RUNNING = 3,	/* a table in use: left alone, no lease */
	IO_EV_RESTORED = 4,	/* PT_BASE read back, 1: for the display's ports, times it was gone */
	IO_EV_STOP = 5,		/* faults, last FAULT_ST1, last fault VA */
	IO_EV_NO_TABLE = 6,	/* the tables could not be allocated */
	IO_EV_NO_IRQ = 7,	/* no GSIV 335 to connect: interrupts, first and last raw vector */
	IO_EV_PAUSE = 8,	/* interrupts off for 10 s: pauses, last FAULT_ST1, last fault VA */
	IO_EV_SMI = 9,		/* SMI common as found: 0x100 | 0x300 << 16, 0x220, 0x234 */
};

/* Reserved in the record ABI for drivers that predate the DISP lease.
 * An event after a confirmed ParentGet leaves this bit clear. */
#define IO_DISP_ASSUMED 0x100u

/* VCU_LEASE's events (V[0]) */
enum { LEASE_ACQUIRE = 1, LEASE_RELEASE = 2 };

/* VCU_DECODE events (V[0]): the first 8 opens, then every 64th; the first
 * register the service was refused (offset, MTKVCU_VDEC_REG_*, value) */
enum { VDEC_EV_OPEN = 1, VDEC_EV_REFUSED = 2 };

#pragma pack(push, 1)
typedef struct {
	ULONG Magic;
	USHORT Version, HeaderSize, EntrySize, Capacity;
	ULONG Next, Session;
	UCHAR Reserved[12];
} REC_HEADER;
typedef struct {
	ULONG Seq;
	UCHAR Writer, Session;
	USHORT Step;
	ULONG Status, TimeMs;
	ULONG V[4];
} REC_ENTRY;
typedef struct {
	REC_HEADER H;
	REC_ENTRY E[REC_ENTRIES];
} RECORD;
#pragma pack(pop)
C_ASSERT(sizeof(REC_HEADER) == 32 && sizeof(REC_ENTRY) == 32 && sizeof(RECORD) == 16384);

#define VCU_BUFFERS (MTKVCU_SERVICE_BUFFERS + 384u)	/* the service's, then the pictures' */
#define VDEC_MAX_SIDE 4096u	/* a picture's, either way up */
#define VDEC_MAX_FRAME_BYTES (64u << 20)
#define VDEC_MAX_BS_BYTES (16u << 20)
#define VDEC_BS_ALIGN 0x10000u
#define VDEC_COMMAND_MS 5000	/* IPI_TIMEOUT_MS, mtk_vcu.c:71 */
#define VDEC_SETTLE_MS 120	/* 6 waits of up to 20 ms, mtk_vcodec_dec_drv.c:405 */
#define GCE_JOBS 8
#define GCE_OWNER 0x80000000u
#define GCE_JOB_MS 1000u
#define GCE_POLL_MS 2
#define GCE_PACKET_BYTES (VCU_GCE_MAX_WORDS * VCU_GCE_WORD_BYTES)

typedef struct {
	PMDL Pages;
	ULONGLONG Iova, Pa, User;	/* User: in the service's address space */
	PVOID Scratch, SystemVa;
	ULONG Count, Bytes, GceUses;
	WDFFILEOBJECT Owner;
	BOOLEAN Native, Retired, Uncertain;	/* Uncertain: a picture may use it until VDEC is off */
} VCU_BUFFER;

typedef enum { GceFree, GceQueued, GceRunning, GceDone } VCU_GCE_STATE;

typedef struct {
	KEVENT Completion;
	WDFFILEOBJECT Service;
	VCU_GCE_STATE State;
	BOOLEAN Waiting, Discard;
	ULONGLONG Sequence, Handle;
	ULONG Codec, Core, Order;
	int32_t Result;
	uint64_t *Words;
	unsigned Count;
	BOOLEAN Buffers[VCU_BUFFERS];
} VCU_GCE_JOB;

typedef struct {
	PUCHAR Registers;
	PVOID Packet;
	PHYSICAL_ADDRESS PacketBus;
	PDMA_ADAPTER Adapter;
	WDFTIMER Timer;
	struct vcu_gce_io Io;
	struct vcu_gce_hw Hw;
	VCU_GCE_JOB Jobs[GCE_JOBS];
	VCU_GCE_JOB *Active;
	ULONGLONG Sequence, Deadline;
	enum codec_engine Engine;
	ULONG EventsReady;
	BOOLEAN ClockHeld, CodecHeld, Unsafe;
} VCU_GCE_CONTEXT;

typedef struct {
	MTK_VDEC_LAYOUT Layout;
	USHORT Buffer;
} VCU_FRAME;

typedef struct {
	WDFFILEOBJECT File;
	PEPROCESS Process;
	struct vdec_inst Instance;
	struct vdec_queue Queue;
	MTK_VDEC_LAYOUT Layout;
	VCU_FRAME Frames[DEC_MAX_FB_NUM];
	USHORT Bitstreams[DEC_MAX_BS_NUM];
	ULONG Width, Height, ReplayIndex, ReplayBytes;
	uint32_t Changed;
	BOOLEAN NeedsDrain, NeedsFlush;
} VCU_SESSION;

typedef struct {
	WDFFILEOBJECT File;
	struct venc_inst Instance;
} VCU_ENCODER_SESSION;

typedef struct {
	WDFDEVICE Device;
	struct vdec_core Decoder;
	struct venc_core Encoder;
	FAST_MUTEX DecoderLock, EncoderLock;
	KMUTEX SessionLock;
	BOOLEAN DecoderBlocked;	/* an IPI may still be in flight on this service */
	VCU_SESSION Sessions[VDEC_CORE_INSTS];
	VCU_ENCODER_SESSION Encoders[VENC_CORE_INSTS];
	struct codec_power Codec;
	KMUTEX CodecLock;
	BOOLEAN CodecReady;
	PUCHAR CodecGates[CODEC_ENGINES];
	VCU_CODEC_IRQ CodecIrq[CODEC_ENGINES];
	BOOLEAN IrqFaultRecorded[CODEC_ENGINES];
	PUCHAR VdecCpuRegs[VCU_VDEC_MMIO_PAGE_COUNT];
	KMUTEX BufferLock;
	BOOLEAN DmaReady, BuffersPending, RetainDma;
	volatile LONG SurpriseRemoved;
	NTSTATUS D0StopStatus;
	VCU_BUFFER Buffers[VCU_BUFFERS];
	VCU_GCE_CONTEXT Gce;
	WDFIOTARGET PowerTarget;
	MTK_VCODEC_POWER_INTERFACE Power;
	NTSTATUS (NTAPI *SetGceClocks)(PVOID, ULONGLONG, BOOLEAN);
	ULONGLONG PowerToken;
	BOOLEAN PowerQueried, ParentHeld;
	struct vcu_core Core;
	KEVENT Slot[VCU_SLOTS];
	FAST_MUTEX InstLock[VCU_CODEC_MAX];
	KEVENT Never;
	ULONG Found;
	ULONG Ranges, Interrupts;
	WDFFILEOBJECT Service;
	PEPROCESS ServiceProcess;	/* owned reference, under BufferLock */
	PMDL ShmemMdl;
	ULONG Hellos;
	RECORD *Rec;
	KMUTEX RecLock;
	/* the IOMMU and the larbs */
	PUCHAR Regs[MMU_BLKS];
	PVOID Table;
	PHYSICAL_ADDRESS TablePa;
	FAST_MUTEX MmuLock;
	BOOLEAN MmuMine;	/* no table in use at the start: ours to take in D0 */
	BOOLEAN MmuIrqLive;	/* connected, under MmuLock */
	WDFINTERRUPT MmuIrq;
	WDFTIMER MmuIrqTimer;	/* ends a pause */
	ULONG MmuPauses;	/* recorded */
	struct mmu_core Mmu;
	struct mmu_boot Boot;
	unsigned short L2Of[MMU_L1_ENTRIES];
	uint8_t L2Used[L2_POOL];
	MTK_MM_IOMMU_DISPLAY_INTERFACE Lease;
	volatile LONG LeaseRefs;
	volatile LONG DisplayPortCalls;
	/* LK's devinfo from DVIN; DevinfoLen 0: none */
	UCHAR Devinfo[VCU_DEVINFO_MAX_BYTES];
	ULONG DevinfoLen;
	volatile LONG VdecOpens, Maps, RegRefused;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, Ctx)

static UNICODE_STRING RecName = RTL_CONSTANT_STRING(L"Mt6789Record");

static void RecWrite(DEVICE_CONTEXT *c, USHORT step, NTSTATUS status, ULONG v0, ULONG v1, ULONG v2, ULONG v3)
{
	RECORD *r;
	REC_ENTRY *e;
	WDFKEY key;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return;
	KeWaitForSingleObject(&c->RecLock, Executive, KernelMode, FALSE, NULL);
	r = c->Rec;
	if (!r) {
		KeReleaseMutex(&c->RecLock, FALSE);
		return;
	}
	r->H.Next++;
	e = &r->E[(r->H.Next - 1) % REC_ENTRIES];
	e->Seq = 0;
	e->Writer = 'V';
	e->Session = (UCHAR)r->H.Session;
	e->Step = step;
	e->Status = (ULONG)status;
	e->TimeMs = (ULONG)(KeQueryInterruptTime() / 10000);
	e->V[0] = v0;
	e->V[1] = v1;
	e->V[2] = v2;
	e->V[3] = v3;
	e->Seq = r->H.Next;
	if (NT_SUCCESS(WdfDeviceOpenRegistryKey(c->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
						 WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		WdfRegistryAssignValue(key, &RecName, REG_BINARY, sizeof(*r), r);
		if ((step & REC_BEGIN) || !NT_SUCCESS(status))
			ZwFlushKey(WdfRegistryWdmGetHandle(key));
		WdfRegistryClose(key);
	}
	KeReleaseMutex(&c->RecLock, FALSE);
}

static void RecOpen(DEVICE_CONTEXT *c)
{
	WDFKEY key;
	ULONG got = 0;
	RECORD *r = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(RECORD), TAG);

	if (!r)
		return;
	if (NT_SUCCESS(WdfDeviceOpenRegistryKey(c->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
						 WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		if (!NT_SUCCESS(WdfRegistryQueryValue(key, &RecName, sizeof(*r), r, &got, NULL)))
			got = 0;
		WdfRegistryClose(key);
	}
	if (got != sizeof(*r) || r->H.Magic != REC_MAGIC || r->H.Version != 1 || r->H.HeaderSize != 32 ||
	    r->H.EntrySize != 32 || r->H.Capacity != REC_ENTRIES) {
		RtlZeroMemory(r, sizeof(*r));
		r->H.Magic = REC_MAGIC;
		r->H.Version = 1;
		r->H.HeaderSize = 32;
		r->H.EntrySize = 32;
		r->H.Capacity = REC_ENTRIES;
	}
	r->H.Session++;
	KeWaitForSingleObject(&c->RecLock, Executive, KernelMode, FALSE, NULL);
	c->Rec = r;
	KeReleaseMutex(&c->RecLock, FALSE);
}

/* vcu_core's operating system part. */
static int64_t OsNowMs(void *ctx)
{
	UNREFERENCED_PARAMETER(ctx);
	return (int64_t)(KeQueryInterruptTime() / 10000);
}

static int OsWait(void *ctx, unsigned slot, volatile uint32_t *word, uint32_t val, int64_t timeout_ms)
{
	DEVICE_CONTEXT *c = ctx;
	LARGE_INTEGER t;
	/* The daemon's receive threads wait in user mode, so the service can
	 * always be stopped; everyone else waits in the kernel, bounded. */
	BOOLEAN user = slot < VCU_SLOT_DONE(0);
	NTSTATUS s;

	if ((uint32_t)InterlockedCompareExchange((volatile LONG *)word, 0, 0) != val)
		return 0;
	t.QuadPart = -timeout_ms * 10000;
	s = KeWaitForSingleObject(&c->Slot[slot], Executive, user ? UserMode : KernelMode, user,
				  timeout_ms < 0 ? NULL : &t);
	if (s == STATUS_TIMEOUT)
		return VCU_E_TIMEDOUT;
	if (s == STATUS_USER_APC || s == STATUS_ALERTED)
		return VCU_E_INTR;
	return 0;
}

static void OsWake(void *ctx, unsigned slot)
{
	DEVICE_CONTEXT *c = ctx;

	KeSetEvent(&c->Slot[slot], IO_NO_INCREMENT, FALSE);
}

static void OsLock(void *ctx, unsigned inst)
{
	ExAcquireFastMutex(&((DEVICE_CONTEXT *)ctx)->InstLock[inst]);
}

static void OsUnlock(void *ctx, unsigned inst)
{
	ExReleaseFastMutex(&((DEVICE_CONTEXT *)ctx)->InstLock[inst]);
}

static const struct vcu_core_ops OsOps = { OsNowMs, OsWait, OsWake, OsLock, OsUnlock };

/* mmu_core's operating system part. */
static uint32_t MmuRd(void *ctx, unsigned blk, uint32_t off)
{
	return READ_REGISTER_ULONG((volatile ULONG *)(((DEVICE_CONTEXT *)ctx)->Regs[blk] + off));
}

static void MmuWr(void *ctx, unsigned blk, uint32_t off, uint32_t val)
{
	WRITE_REGISTER_ULONG((volatile ULONG *)(((DEVICE_CONTEXT *)ctx)->Regs[blk] + off), val);
}

/* The tables are write-combined; the walker reads memory, not the CPU's
 * caches. Complete the table writes before the register write after. */
static void MmuSync(void *ctx)
{
	UNREFERENCED_PARAMETER(ctx);
	KeMemoryBarrier();
#if defined(_M_ARM64)
	__dsb(_ARM64_BARRIER_SY);
#endif
}

static void MmuDelay(void *ctx, unsigned us)
{
	UNREFERENCED_PARAMETER(ctx);
	KeStallExecutionProcessor(us);
}

static const struct mmu_ops MmuOps = { MmuRd, MmuWr, MmuSync, MmuDelay };

static NTSTATUS MmuStatus(int r)
{
	switch (r) {
	case MMU_OK:
		return STATUS_SUCCESS;
	case MMU_E_RANGE:
		return STATUS_INVALID_PARAMETER;
	case MMU_E_NOMEM:
		return STATUS_INSUFFICIENT_RESOURCES;
	case MMU_E_TIMEOUT:
		return STATUS_IO_TIMEOUT;
	case MMU_E_BUSY:
		return STATUS_DEVICE_BUSY;
	case MMU_E_IO:
		return STATUS_DEVICE_HARDWARE_ERROR;
	default:
		return STATUS_DEVICE_NOT_READY;
	}
}

/* The IOMMU is in DISP, independently of the VDEC/VENC power gates.
 * The ACPI dependency supplies ordering. Ask the active SPM0 instance to
 * confirm the live domain before any IOMMU or larb register access. */
static NTSTATUS SpmQueryRemove(WDFIOTARGET target)
{
	UNREFERENCED_PARAMETER(target);
	return STATUS_DEVICE_BUSY;
}

static NTSTATUS SpmParent(DEVICE_CONTEXT *c, BOOLEAN get)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	PVOID ctx = v->Header.Context;
	NTSTATUS s;

	if (!c->PowerQueried || !c->PowerToken)
		return STATUS_DEVICE_NOT_READY;
	if (get == c->ParentHeld)
		return STATUS_SUCCESS;
	s = v->Enter(ctx, c->PowerToken);
	if (s != STATUS_SUCCESS)
		return s;
	s = get ? v->ParentGet(ctx, c->PowerToken) : v->ParentPut(ctx, c->PowerToken);
	if (s == STATUS_SUCCESS)
		c->ParentHeld = get;
	v->Leave(ctx, c->PowerToken, FALSE);
	return s;
}

static void SpmDetach(DEVICE_CONTEXT *c)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	PVOID ctx = v->Header.Context;

	if (c->PowerQueried && v->Header.InterfaceDereference)
		v->Header.InterfaceDereference(ctx);
	c->PowerQueried = FALSE;
	c->SetGceClocks = NULL;
	RtlZeroMemory(v, sizeof(*v));
	if (c->PowerTarget) {
		WdfIoTargetClose(c->PowerTarget);
		WdfObjectDelete(c->PowerTarget);
		c->PowerTarget = NULL;
	}
}

static NTSTATUS SpmClose(DEVICE_CONTEXT *c)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	NTSTATUS s;

	if (c->PowerQueried && c->PowerToken) {
		s = SpmParent(c, FALSE);
		if (s != STATUS_SUCCESS)
			return s;
		s = v->Release(v->Header.Context, c->PowerToken);
		if (s != STATUS_SUCCESS)
			return s;
		c->PowerToken = 0;
	}
	SpmDetach(c);
	return STATUS_SUCCESS;
}

static NTSTATUS SpmConnect(DEVICE_CONTEXT *c)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	PZZWSTR paths = NULL;
	UNICODE_STRING link;
	WDF_IO_TARGET_OPEN_PARAMS params;
	WDF_OBJECT_ATTRIBUTES attrs;
	MTK_VCODEC_POWER_GCE_INTERFACE gce = {0};
	USHORT version = MTK_VCODEC_POWER_GCE_VERSION;
	USHORT minimum = sizeof(gce);
	NTSTATUS s;

	if (c->PowerToken)
		return STATUS_DEVICE_BUSY;
	s = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_VCODEC_POWER, NULL, 0, &paths);
	if (s != STATUS_SUCCESS)
		return s;
	if (!paths)
		return STATUS_DEVICE_NOT_READY;
	RtlInitUnicodeString(&link, paths);
	if (!link.Length || paths[link.Length / sizeof(WCHAR)] || paths[link.Length / sizeof(WCHAR) + 1]) {
		ExFreePool(paths);
		return STATUS_DEVICE_NOT_READY;
	}
	WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
	attrs.ParentObject = c->Device;
	s = WdfIoTargetCreate(c->Device, &attrs, &c->PowerTarget);
	if (NT_SUCCESS(s)) {
		WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&params, &link, FILE_READ_ATTRIBUTES);
		params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
		params.EvtIoTargetQueryRemove = SpmQueryRemove;
		s = WdfIoTargetOpen(c->PowerTarget, &params);
		if (!NT_SUCCESS(s)) {
			WdfObjectDelete(c->PowerTarget);
			c->PowerTarget = NULL;
		}
	}
	ExFreePool(paths);
	if (!NT_SUCCESS(s))
		return s;
	s = WdfIoTargetQueryForInterface(c->PowerTarget, &GUID_MTK_VCODEC_POWER_INTERFACE_V1,
					 &gce.Codec.Header, sizeof(gce), version, NULL);
	if (s == STATUS_SUCCESS) {
		*v = gce.Codec;
		c->SetGceClocks = gce.SetGceClocks;
	} else if (s == STATUS_NOT_SUPPORTED || s == STATUS_REVISION_MISMATCH) {
		version = MTK_VCODEC_POWER_CLOCK_VERSION;
		minimum = sizeof(*v);
		s = WdfIoTargetQueryForInterface(c->PowerTarget, &GUID_MTK_VCODEC_POWER_INTERFACE_V1,
						&v->Header, sizeof(*v), version, NULL);
	}
	if (s == STATUS_NOT_SUPPORTED || s == STATUS_REVISION_MISMATCH) {
		version = MTK_VCODEC_POWER_INTERFACE_VERSION;
		RtlZeroMemory(v, sizeof(*v));
		s = WdfIoTargetQueryForInterface(c->PowerTarget, &GUID_MTK_VCODEC_POWER_INTERFACE_V1,
						 &v->Header, sizeof(*v), version, NULL);
	}
	if (s == STATUS_SUCCESS) {
		c->PowerQueried = TRUE;
		if (v->Header.Version != version || v->Header.Size < minimum ||
		    (version == MTK_VCODEC_POWER_GCE_VERSION && !c->SetGceClocks) ||
		    !v->Header.InterfaceDereference || !v->Acquire || !v->Enter || !v->Leave || !v->Release ||
		    !v->ParentGet || !v->ParentPut || !v->Read32 || !v->Write32 || !v->SetVcoreFloor)
			s = STATUS_DEVICE_CONFIGURATION_ERROR;
		else
			s = v->Acquire(v->Header.Context, &c->PowerToken);
	}
	if (s == STATUS_SUCCESS)
		s = SpmParent(c, TRUE);
	if (s != STATUS_SUCCESS)
		(void)SpmClose(c);
	return s;
}

/* CodecRead and CodecWrite pass a codec_region on as the broker's region.
 * Each enum is checked against the numbers on its own: MSVC's C5287 fires
 * on a comparison of the two enum types even through (int) casts. */
C_ASSERT(CODEC_SPM == 0 && CODEC_INFRA == 1 && CODEC_TOP == 2 && CODEC_PLL == 3);
C_ASSERT(MtkVcodecPowerSpm == 0 && MtkVcodecPowerInfra == 1 &&
	 MtkVcodecPowerTopckgen == 2 && MtkVcodecPowerApmixed == 3);

static int CodecRead(void *ctx, enum codec_region region, uint32_t offset, uint32_t *value)
{
	DEVICE_CONTEXT *c = ctx;

	if (region <= CODEC_PLL) {
		ULONG word;
		NTSTATUS s = c->Power.Read32(c->Power.Header.Context, c->PowerToken,
					    (MTK_VCODEC_POWER_REGION)region, offset, &word);
		if (s != STATUS_SUCCESS)
			return CODEC_POWER_IO;
		*value = word;
	} else {
		PUCHAR regs = c->CodecGates[region - CODEC_DEC_GATE];

		*value = READ_REGISTER_ULONG((volatile ULONG *)(regs + offset));
	}
	return CODEC_POWER_OK;
}

static int CodecWrite(void *ctx, enum codec_region region, uint32_t offset, uint32_t value)
{
	DEVICE_CONTEXT *c = ctx;

	if (region <= CODEC_PLL) {
		NTSTATUS s = c->Power.Write32(c->Power.Header.Context, c->PowerToken,
					     (MTK_VCODEC_POWER_REGION)region, offset, value);
		return s == STATUS_SUCCESS ? CODEC_POWER_OK : CODEC_POWER_IO;
	}
	WRITE_REGISTER_ULONG((volatile ULONG *)(c->CodecGates[region - CODEC_DEC_GATE] + offset), value);
	return CODEC_POWER_OK;
}

static int CodecFloor(void *ctx, uint32_t uv)
{
	DEVICE_CONTEXT *c = ctx;
	NTSTATUS s = c->Power.SetVcoreFloor(c->Power.Header.Context, c->PowerToken, uv);

	return s == STATUS_SUCCESS ? CODEC_POWER_OK : CODEC_POWER_IO;
}

static void CodecDelay(void *ctx, unsigned us)
{
	UNREFERENCED_PARAMETER(ctx);
	while (us > 50) {
		KeStallExecutionProcessor(50);
		us -= 50;
	}
	KeStallExecutionProcessor(us);
}

static unsigned CodecLarb(enum codec_engine engine)
{
	return engine == CODEC_VDEC ? MMU_BLK_LARB4 : MMU_BLK_LARB7;
}

static int CodecRoute(void *ctx, enum codec_engine engine, int enable)
{
	DEVICE_CONTEXT *c = ctx;
	enum mmu_codec_engine mmuEngine = engine == CODEC_VDEC ? MMU_CODEC_VDEC : MMU_CODEC_VENC;
	int r;

	if (!c->Regs[CodecLarb(engine)])
		return CODEC_POWER_OFFLINE;
	ExAcquireFastMutex(&c->MmuLock);
	r = mmu_codec_route(&c->Mmu, mmuEngine, enable);
	ExReleaseFastMutex(&c->MmuLock);
	return r == MMU_OK ? CODEC_POWER_OK : CODEC_POWER_IO;
}

static const struct codec_power_ops CodecOps = { CodecRead, CodecWrite, CodecFloor, CodecDelay, CodecRoute };

enum codec_action { CodecGet, CodecPut, CodecDrop, CodecDrain };

static NTSTATUS CodecStatus(int r)
{
	switch (r) {
	case CODEC_POWER_OK:
		return STATUS_SUCCESS;
	case CODEC_POWER_BUSY:
		return STATUS_DEVICE_BUSY;
	case CODEC_POWER_OFFLINE:
		return STATUS_DEVICE_NOT_READY;
	case CODEC_POWER_INVALID:
		return STATUS_INVALID_PARAMETER;
	default:
		return STATUS_DEVICE_HARDWARE_ERROR;
	}
}

static void CloseCodecIrqs(DEVICE_CONTEXT *c)
{
	for (ULONG i = 0; i < CODEC_ENGINES; i++)
		VcuIrqPark(&c->CodecIrq[i], TRUE);
}

/* Under CodecLock: a codec interrupt's fault goes into the record once. */
static void CodecIrqFault(DEVICE_CONTEXT *c, ULONG i)
{
	ULONG rawStatus;
	int fault = VcuIrqMaskFault(&c->CodecIrq[i], &rawStatus);
	NTSTATUS s = fault == CODEC_IRQ_TIMEOUT ? STATUS_IO_TIMEOUT :
		     fault == CODEC_IRQ_UNSUPPORTED ? STATUS_NOT_SUPPORTED : STATUS_DEVICE_HARDWARE_ERROR;

	if (!fault || c->IrqFaultRecorded[i])
		return;
	c->IrqFaultRecorded[i] = TRUE;
	RecWrite(c, VCU_IRQ, s, i + 1, rawStatus, (ULONG)fault, 0);
}

static VOID EvtCodecIrqFault(WDFWORKITEM work)
{
	WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(work);
	DEVICE_CONTEXT *c = Ctx(device);

	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	for (ULONG i = 0; i < CODEC_ENGINES; i++)
		CodecIrqFault(c, i);
	KeReleaseMutex(&c->CodecLock, FALSE);
}

/* A codec that lost its last hold is off: its next use starts without the
 * last one's interrupt fault. */
static void CodecOff(DEVICE_CONTEXT *c, enum codec_engine engine)
{
	if (c->Codec.island[engine].floor_uv)
		return;
	CodecIrqFault(c, engine);
	VcuIrqReset(&c->CodecIrq[engine]);
	c->IrqFaultRecorded[engine] = FALSE;
}

/* A codec's translation fault is over once no codec has a route. */
static BOOLEAN CodecDmaReady(DEVICE_CONTEXT *c)
{
	BOOLEAN ready;

	ExAcquireFastMutex(&c->MmuLock);
	mmu_codec_recover(&c->Mmu);
	ready = !mmu_codec_faulted(&c->Mmu);
	ExReleaseFastMutex(&c->MmuLock);
	return ready;
}

/* CodecLock owns queue scheduling and the GCE registers. BufferLock
 * protects service pins, taken after CodecLock while a packet is bound. */
static uint32_t GceRead(void *context, uint32_t offset)
{
	VCU_GCE_CONTEXT *g = context;

	return READ_REGISTER_ULONG((volatile ULONG *)(g->Registers + offset));
}

static void GceWrite(void *context, uint32_t offset, uint32_t value)
{
	VCU_GCE_CONTEXT *g = context;

	WRITE_REGISTER_ULONG((volatile ULONG *)(g->Registers + offset), value);
}

static int GcePowerGet(DEVICE_CONTEXT *c, enum codec_engine engine)
{
	VCU_GCE_CONTEXT *g = &c->Gce;
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	PVOID ctx = v->Header.Context;
	NTSTATUS s = v->Enter(ctx, c->PowerToken);
	int r;

	if (s != STATUS_SUCCESS)
		return VCU_GCE_OFFLINE;
	r = VCU_GCE_OK;
	if (!g->ClockHeld) {
		s = c->SetGceClocks(ctx, c->PowerToken, TRUE);
		if (s == STATUS_SUCCESS) {
			g->ClockHeld = TRUE;
			g->EventsReady = 0;
		} else {
			r = VCU_GCE_IO;
		}
	}
	/* Check both channels sharing this engine's events before touching
	 * the codec island or clearing the codec's event tokens. */
	if (!r)
		r = vcu_gce_channels_idle(&g->Io, engine == CODEC_VDEC ? VCU_VDEC : VCU_VENC);
	if (!r) {
		r = codec_power_get(&c->Codec, engine, GCE_OWNER, 1);
		if (!r) {
			g->CodecHeld = TRUE;
			g->Engine = engine;
		}
	}
	v->Leave(ctx, c->PowerToken, c->Codec.faulted != 0);
	if (!r && !(g->EventsReady & (1u << engine))) {
		vcu_gce_clear_events(&g->Io, engine == CODEC_VDEC ? VCU_VDEC : VCU_VENC);
		g->EventsReady |= 1u << engine;
	}
	return r;
}

static int GcePowerPut(DEVICE_CONTEXT *c, BOOLEAN keepClock)
{
	VCU_GCE_CONTEXT *g = &c->Gce;
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	PVOID ctx = v->Header.Context;
	NTSTATUS s;
	int r = VCU_GCE_OK;

	if (!g->CodecHeld && (keepClock || !g->ClockHeld))
		return VCU_GCE_OK;
	s = v->Enter(ctx, c->PowerToken);
	if (s != STATUS_SUCCESS) {
		c->Codec.faulted = 1;
		return VCU_GCE_IO;
	}
	if (!keepClock && g->ClockHeld) {
		s = c->SetGceClocks(ctx, c->PowerToken, FALSE);
		if (s == STATUS_SUCCESS)
			g->ClockHeld = FALSE;
		else
			r = VCU_GCE_IO;
	}
	if (!r && g->CodecHeld) {
		r = codec_power_put(&c->Codec, g->Engine, GCE_OWNER, 1);
		if (!r)
			g->CodecHeld = FALSE;
	}
	if (r)
		c->Codec.faulted = 1;
	v->Leave(ctx, c->PowerToken, c->Codec.faulted != 0);
	if (!g->CodecHeld)
		CodecOff(c, g->Engine);
	return r;
}

typedef struct {
	DEVICE_CONTEXT *Device;
	VCU_GCE_JOB *Job;
} GCE_BINDING;

static int GceOwnedScratch(void *arg, uint64_t pa, uint32_t bytes)
{
	GCE_BINDING *bind = arg;

	for (ULONG i = 0; i < VCU_BUFFERS; i++) {
		const VCU_BUFFER *b = &bind->Device->Buffers[i];

		if (b->Pages && b->Pa && b->Bytes >= bytes && pa >= b->Pa && pa - b->Pa <= b->Bytes - bytes) {
			bind->Job->Buffers[i] = TRUE;
			return 1;
		}
	}
	return 0;
}

static void GceSyncScratch(DEVICE_CONTEXT *c, VCU_GCE_JOB *job, BOOLEAN finished)
{
	if (finished)
		MmuSync(c);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	for (ULONG i = 0; i < VCU_BUFFERS; i++) {
		if (job->Buffers[i] && c->Buffers[i].Pa) {
			VCU_BUFFER *b = &c->Buffers[i];

			if (b->Scratch == b->SystemVa) {
				if (!finished)
					KeFlushIoBuffers(b->Pages, FALSE, TRUE);
				KeFlushIoBuffers(b->Pages, TRUE, TRUE);
			} else if (finished) {
				RtlCopyMemory(b->SystemVa, b->Scratch, b->Bytes);
			} else {
				RtlCopyMemory(b->Scratch, b->SystemVa, b->Bytes);
			}
		}
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
}

static void ReapVdecBuffers(DEVICE_CONTEXT *c);

static void GceComplete(DEVICE_CONTEXT *c, VCU_GCE_JOB *job, int32_t result, BOOLEAN unpin)
{
	if (job->Words) {
		ExFreePoolWithTag(job->Words, TAG);
		job->Words = NULL;
	}
	if (unpin) {
		KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
		for (ULONG i = 0; i < VCU_BUFFERS; i++)
			if (job->Buffers[i])
				c->Buffers[i].GceUses--;
		ReapVdecBuffers(c);
		KeReleaseMutex(&c->BufferLock, FALSE);
	}
	job->Result = result;
	job->State = job->Discard && !job->Waiting ? GceFree : GceDone;
	KeSetEvent(&job->Completion, IO_NO_INCREMENT, FALSE);
}

static void GcePoison(DEVICE_CONTEXT *c)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;

	c->Gce.Unsafe = TRUE;
	c->Codec.faulted = 1;
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	c->RetainDma = TRUE;
	KeReleaseMutex(&c->BufferLock, FALSE);
	if (c->PowerQueried && !c->SurpriseRemoved && v->Enter(v->Header.Context, c->PowerToken) == STATUS_SUCCESS)
		v->Leave(v->Header.Context, c->PowerToken, TRUE);
}

static void GceFinish(DEVICE_CONTEXT *c, int32_t result, BOOLEAN unavailable)
{
	VCU_GCE_JOB *job = c->Gce.Active;
	int stop;

	if (!job)
		return;
	stop = unavailable ? VCU_GCE_IO : vcu_gce_stop(&c->Gce.Hw);
	if (stop) {
		GcePoison(c);
		result = stop;
	} else {
		GceSyncScratch(c, job, TRUE);
		if (GcePowerPut(c, TRUE))
			result = VCU_GCE_IO;
	}
	c->Gce.Active = NULL;
	if (result)
		RecWrite(c, VCU_GCE, result == VCU_GCE_TIMEOUT ? STATUS_IO_TIMEOUT : STATUS_DEVICE_HARDWARE_ERROR,
			 job->Codec, job->Core, job->Order, (ULONG)result);
	GceComplete(c, job, result, !stop);
}

static void GceCancel(DEVICE_CONTEXT *c, BOOLEAN discard, BOOLEAN unavailable)
{
	VCU_GCE_CONTEXT *g = &c->Gce;

	if (g->Timer)
		(void)WdfTimerStop(g->Timer, FALSE);
	GceFinish(c, VCU_E_INTR, unavailable || c->SurpriseRemoved || !c->ParentHeld);
	for (ULONG i = 0; i < GCE_JOBS; i++) {
		VCU_GCE_JOB *job = &g->Jobs[i];

		if (job->State == GceFree)
			continue;
		job->Discard = job->Discard || discard;
		if (job->State == GceQueued)
			GceComplete(c, job, VCU_E_INTR, TRUE);
		else if (discard && !job->Waiting && job->State == GceDone)
			job->State = GceFree;
	}
	if (!unavailable && !g->Unsafe && !c->Codec.faulted && !c->SurpriseRemoved && c->ParentHeld)
		(void)GcePowerPut(c, FALSE);
}

static VCU_GCE_JOB *GceOldest(VCU_GCE_CONTEXT *g, WDFFILEOBJECT service, const struct gce_obj *wait)
{
	VCU_GCE_JOB *oldest = NULL;

	for (ULONG i = 0; i < GCE_JOBS; i++) {
		VCU_GCE_JOB *job = &g->Jobs[i];
		int match = wait ? job->State != GceFree && !job->Discard && job->Service == service &&
				   job->Handle == wait->gce_handle && job->Codec == wait->codec_type :
				   job->State == GceQueued;

		if (match && (!oldest || job->Sequence < oldest->Sequence))
			oldest = job;
	}
	return oldest;
}

static void GcePump(DEVICE_CONTEXT *c)
{
	VCU_GCE_CONTEXT *g = &c->Gce;
	VCU_GCE_JOB *job;
	int r;

	if (g->Active) {
		r = vcu_gce_poll(&g->Hw);
		if (r == 1 && KeQueryInterruptTime() < g->Deadline) {
			WdfTimerStart(g->Timer, WDF_REL_TIMEOUT_IN_MS(GCE_POLL_MS));
			return;
		}
		GceFinish(c, r == 1 ? VCU_GCE_TIMEOUT : r, FALSE);
	}
	while (c->CodecReady && !c->Codec.faulted && (job = GceOldest(g, NULL, NULL)) != NULL) {
		enum codec_engine engine = job->Codec == VCU_VDEC ? CODEC_VDEC : CODEC_VENC;

		r = GcePowerGet(c, engine);
		if (r) {
			GceComplete(c, job, r, TRUE);
			continue;
		}
		GceSyncScratch(c, job, FALSE);
		RtlCopyMemory(g->Packet, job->Words, (size_t)job->Count * VCU_GCE_WORD_BYTES);
		job->State = GceRunning;
		g->Active = job;
		g->Deadline = KeQueryInterruptTime() + (ULONGLONG)GCE_JOB_MS * 10000u;
		r = vcu_gce_start(&g->Hw, (unsigned)vcu_gce_thread(job->Codec, job->Core), g->PacketBus.QuadPart,
				  job->Count);
		if (!r) {
			WdfTimerStart(g->Timer, WDF_REL_TIMEOUT_IN_MS(GCE_POLL_MS));
			return;
		}
		GceFinish(c, r, FALSE);
	}
	GceCancel(c, FALSE, FALSE);
}

static VOID EvtGceTimer(WDFTIMER timer)
{
	DEVICE_CONTEXT *c = Ctx((WDFDEVICE)WdfTimerGetParentObject(timer));

	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	if (c->CodecReady && !c->SurpriseRemoved)
		GcePump(c);
	KeReleaseMutex(&c->CodecLock, FALSE);
}

/* BufferLock serializes the HAL adapter and its common buffers. The GCE
 * controller's bus address need not equal the CPU physical address. */
static PDMA_ADAPTER GceAdapter(DEVICE_CONTEXT *c)
{
	DEVICE_DESCRIPTION desc = {0};
	ULONG registers;

	if (!c->Gce.Adapter) {
		desc.Version = DEVICE_DESCRIPTION_VERSION3;
		desc.Master = TRUE;
		desc.ScatterGather = TRUE;
		desc.Dma32BitAddresses = TRUE;
		desc.DmaAddressWidth = 32;
		desc.MaximumLength = GCE_PACKET_BYTES;
		desc.InterfaceType = Internal;
		c->Gce.Adapter = IoGetDmaAdapter(WdfDeviceWdmGetPhysicalDevice(c->Device), &desc, &registers);
	}
	return c->Gce.Adapter;
}

static BOOLEAN GceBusRange(PHYSICAL_ADDRESS bus, ULONG bytes)
{
	return bus.QuadPart > 0 && (ULONGLONG)bus.QuadPart + bytes <= 0x100000000ull &&
	       !(bus.LowPart & (VCU_GCE_WORD_BYTES - 1u));
}

static PVOID GceCommon(DEVICE_CONTEXT *c, ULONG bytes, PPHYSICAL_ADDRESS logical)
{
	PDMA_ADAPTER adapter = GceAdapter(c);
	PVOID va;

	if (!adapter)
		return NULL;
	va = adapter->DmaOperations->AllocateCommonBuffer(adapter, bytes, logical, FALSE);
	if (va && !GceBusRange(*logical, bytes)) {
		adapter->DmaOperations->FreeCommonBuffer(adapter, bytes, *logical, va, FALSE);
		return NULL;
	}
	return va;
}

static int GcePacketAllocate(DEVICE_CONTEXT *c)
{
	VCU_GCE_CONTEXT *g = &c->Gce;

	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (!g->Packet)
		g->Packet = GceCommon(c, GCE_PACKET_BYTES, &g->PacketBus);
	KeReleaseMutex(&c->BufferLock, FALSE);
	return g->Packet ? VCU_GCE_OK : VCU_GCE_NOSPACE;
}

static int GceMapScratch(DEVICE_CONTEXT *c, VCU_BUFFER *b)
{
	PDMA_ADAPTER a = GceAdapter(c);
	PHYSICAL_ADDRESS logical = {0};

	if (!a)
		return VCU_GCE_OFFLINE;
	b->SystemVa = MmGetSystemAddressForMdlSafe(b->Pages, NormalPagePriority | MdlMappingNoExecute);
	if (!b->SystemVa)
		return VCU_GCE_NOSPACE;
	if (a->DmaOperations->Size >= FIELD_OFFSET(DMA_OPERATIONS, CreateCommonBufferFromMdl) +
				      sizeof(a->DmaOperations->CreateCommonBufferFromMdl) &&
	    a->DmaOperations->CreateCommonBufferFromMdl &&
	    NT_SUCCESS(a->DmaOperations->CreateCommonBufferFromMdl(a, b->Pages, NULL, 0, &logical))) {
		if (GceBusRange(logical, PAGE_SIZE))
			b->Scratch = b->SystemVa;
		else
			a->DmaOperations->FreeCommonBuffer(a, PAGE_SIZE, logical, b->SystemVa, TRUE);
	}
	if (!b->Scratch)
		b->Scratch = GceCommon(c, PAGE_SIZE, &logical);
	if (!b->Scratch)
		return VCU_GCE_NOSPACE;
	b->Pa = logical.QuadPart;
	return VCU_GCE_OK;
}

static int32_t GceSubmit(DEVICE_CONTEXT *c, WDFFILEOBJECT service, const struct mtkvcu_gce_submit *request,
			 size_t length)
{
	VCU_GCE_CONTEXT *g = &c->Gce;
	VCU_GCE_JOB *job = NULL;
	GCE_BINDING binding;
	int32_t r = VCU_GCE_OFFLINE;
	unsigned capacity;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL || length < sizeof(*request) ||
	    !request->handle || request->count > VCODEC_CMDQ_CMD_MAX ||
	    length != sizeof(*request) + (size_t)request->count * sizeof(struct mtkvcu_gce_op) ||
	    vcu_gce_thread(request->codec, request->core) < 0)
		return VCU_GCE_INVALID;
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	if (service != c->Service || !c->CodecReady || c->Codec.faulted || c->SurpriseRemoved ||
	    !c->SetGceClocks || !g->Registers || !g->Timer || c->Core.run_seen != 1 || !CodecDmaReady(c))
		goto out;
	for (ULONG i = 0; i < GCE_JOBS; i++) {
		if (g->Jobs[i].State == GceFree) {
			job = &g->Jobs[i];
			break;
		}
	}
	if (!job || g->Sequence == ~(ULONGLONG)0) {
		r = VCU_GCE_BUSY;
		goto out;
	}
	r = GcePacketAllocate(c);
	if (r)
		goto out;
	capacity = request->count * 8u + 2u;
	job->Words = ExAllocatePool2(POOL_FLAG_NON_PAGED, (size_t)capacity * sizeof(*job->Words), TAG);
	if (!job->Words) {
		r = VCU_GCE_NOSPACE;
		goto out;
	}
	RtlZeroMemory(job->Buffers, sizeof(job->Buffers));
	binding.Device = c;
	binding.Job = job;
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	r = vcu_gce_compile(request, (const struct mtkvcu_gce_op *)(request + 1), GceOwnedScratch, &binding,
			    g->PacketBus.QuadPart, job->Words, capacity, &job->Count);
	if (!r) {
		/* Codec address registers can refer to any valid codec IOVA.
		 * Keep those mappings and the selected physical operands live. */
		for (ULONG i = 0; i < VCU_BUFFERS; i++) {
			if (c->Buffers[i].Iova)
				job->Buffers[i] = TRUE;
			if (job->Buffers[i])
				c->Buffers[i].GceUses++;
		}
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
	if (r) {
		ExFreePoolWithTag(job->Words, TAG);
		job->Words = NULL;
		goto out;
	}
	job->Service = service;
	job->Sequence = ++g->Sequence;
	job->Handle = request->handle;
	job->Codec = request->codec;
	job->Core = request->core;
	job->Order = request->order;
	job->Waiting = job->Discard = FALSE;
	KeClearEvent(&job->Completion);
	job->State = GceQueued;
	if (!g->Active)
		GcePump(c);
out:
	KeReleaseMutex(&c->CodecLock, FALSE);
	return r;
}

static int32_t GceWait(DEVICE_CONTEXT *c, WDFFILEOBJECT service, const struct gce_obj *obj)
{
	VCU_GCE_JOB *job;
	LARGE_INTEGER wait;
	NTSTATUS s;
	int32_t r;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL || !obj->gce_handle ||
	    (obj->codec_type != VCU_VDEC && obj->codec_type != VCU_VENC))
		return VCU_GCE_INVALID;
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	job = GceOldest(&c->Gce, service, obj);
	if (!job || job->Waiting) {
		KeReleaseMutex(&c->CodecLock, FALSE);
		return job ? VCU_GCE_BUSY : VCU_GCE_INVALID;
	}
	job->Waiting = TRUE;
	KeReleaseMutex(&c->CodecLock, FALSE);

	wait.QuadPart = -(LONGLONG)(GCE_JOBS + 1) * GCE_JOB_MS * 10000;
	s = KeWaitForSingleObject(&job->Completion, Executive, UserMode, TRUE, &wait);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	job->Waiting = FALSE;
	if (job->State == GceDone && (s == STATUS_SUCCESS || job->Discard)) {
		r = job->Discard ? VCU_E_INTR : job->Result;
		job->State = GceFree;
	} else {
		r = s == STATUS_TIMEOUT ? VCU_GCE_TIMEOUT : VCU_E_INTR;
	}
	KeReleaseMutex(&c->CodecLock, FALSE);
	return r;
}

static BOOLEAN GceEngineBusy(DEVICE_CONTEXT *c, enum codec_engine engine)
{
	ULONG codec = engine == CODEC_VDEC ? VCU_VDEC : VCU_VENC;

	for (ULONG i = 0; i < GCE_JOBS; i++) {
		VCU_GCE_JOB *job = &c->Gce.Jobs[i];

		if ((job->State == GceQueued || job->State == GceRunning) && job->Codec == codec)
			return TRUE;
	}
	return FALSE;
}

/* CodecLock serializes admission, the journal and D0 teardown. The
 * provider mutex spans one transition on the same PASSIVE_LEVEL thread. */
static int CodecTransition(DEVICE_CONTEXT *c, enum codec_action action, enum codec_engine engine,
			   uint32_t owner, int powerOnly)
{
	MTK_VCODEC_POWER_INTERFACE *v = &c->Power;
	int r = CODEC_POWER_OFFLINE;
	NTSTATUS s;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL || InterlockedCompareExchange(&c->SurpriseRemoved, 0, 0))
		return r;
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	if (action == CodecDrain) {
		c->CodecReady = FALSE;
		GceCancel(c, FALSE, FALSE);
		CloseCodecIrqs(c);
	} else if (((action == CodecPut && !powerOnly) || action == CodecDrop) &&
		   c->Codec.island[engine].active_owner == owner && owner) {
		VcuIrqPark(&c->CodecIrq[engine], FALSE);
	}
	if (c->Codec.faulted) {
		r = CODEC_POWER_IO;
		goto out;
	}
	if (action == CodecGet && !powerOnly && GceEngineBusy(c, engine)) {
		r = CODEC_POWER_BUSY;
		goto out;
	}
	if ((action == CodecDrain && !c->Codec.floor_uv) ||
	    ((action == CodecDrop || action == CodecPut) && !c->Codec.island[engine].floor_uv)) {
		r = action == CodecPut ? CODEC_POWER_INVALID : CODEC_POWER_OK;
		goto out;
	}
	if ((action == CodecGet && (!c->CodecReady || !c->CodecGates[engine] || !c->Regs[CodecLarb(engine)] ||
				    c->Core.run_seen != 1 || !CodecDmaReady(c) ||
				    (!powerOnly && !VcuIrqAvailable(&c->CodecIrq[engine])))) ||
	    !c->PowerQueried || v->Header.Version < MTK_VCODEC_POWER_CLOCK_VERSION ||
	    !c->PowerToken || !c->ParentHeld)
		goto out;
	s = v->Enter(v->Header.Context, c->PowerToken);
	if (s != STATUS_SUCCESS) {
		r = s == STATUS_DEVICE_BUSY ? CODEC_POWER_BUSY : CODEC_POWER_OFFLINE;
		goto out;
	}
	switch (action) {
	case CodecGet:
		r = codec_power_get(&c->Codec, engine, owner, powerOnly);
		break;
	case CodecPut:
		r = codec_power_put(&c->Codec, engine, owner, powerOnly);
		break;
	case CodecDrop:
		r = codec_power_drop(&c->Codec, engine, owner);
		break;
	case CodecDrain:
		r = codec_power_drain(&c->Codec);
		break;
	}
	v->Leave(v->Header.Context, c->PowerToken, c->Codec.faulted != 0);
	if ((action == CodecPut || action == CodecDrop) && r == CODEC_POWER_OK)
		CodecOff(c, engine);
	if (action == CodecGet && !powerOnly && r == CODEC_POWER_OK) {
		VCU_CODEC_IRQ *irq = &c->CodecIrq[engine];

		r = VcuIrqArm(irq, WdfDeviceWdmGetPhysicalDevice(c->Device), owner);
		if (r != CODEC_POWER_OK) {
			VcuIrqPark(irq, FALSE);
			s = v->Enter(v->Header.Context, c->PowerToken);
			if (s == STATUS_SUCCESS) {
				int rollback = codec_power_put(&c->Codec, engine, owner, 0);

				v->Leave(v->Header.Context, c->PowerToken, c->Codec.faulted != 0);
				if (rollback != CODEC_POWER_OK)
					r = CODEC_POWER_IO;
				else
					CodecOff(c, engine);
			} else {
				r = CODEC_POWER_IO;
			}
		}
	}
out:
	if (r != CODEC_POWER_OK)
		RecWrite(c, VCU_CODEC_POWER, CodecStatus(r), action, engine, owner, c->Codec.floor_uv);
	KeReleaseMutex(&c->CodecLock, FALSE);
	return r;
}

/* The display lease (MtkMmIommuInterface.h): the context is the device's. */
C_ASSERT(sizeof(PFN_NUMBER) == sizeof(uint64_t));

static VOID NTAPI LeaseReference(PVOID ctx)
{
	InterlockedIncrement(&((DEVICE_CONTEXT *)ctx)->LeaseRefs);
}

static VOID NTAPI LeaseDereference(PVOID ctx)
{
	InterlockedDecrement(&((DEVICE_CONTEXT *)ctx)->LeaseRefs);
}

static BOOLEAN DisplayLeaseReady(DEVICE_CONTEXT *c)
{
	return InterlockedCompareExchange(&c->DisplayPortCalls, 0, 0) >= 0;
}

static NTSTATUS NTAPI LeaseAcquire(PVOID ctx, ULONGLONG FbPa, ULONG FbBytes, PULONGLONG Token, PULONG WindowBase,
				   PULONG WindowSize)
{
	DEVICE_CONTEXT *c = ctx;
	uint64_t token = 0;
	uint32_t base = 0, size = 0;
	NTSTATUS s;

	if (!Token || !WindowBase || !WindowSize || KeGetCurrentIrql() != PASSIVE_LEVEL)
		return STATUS_INVALID_PARAMETER;
	ExAcquireFastMutex(&c->MmuLock);
	s = DisplayLeaseReady(c) ? MmuStatus(mmu_disp_acquire(&c->Mmu, FbPa, FbBytes, &token, &base, &size)) :
				   STATUS_DEVICE_NOT_READY;
	ExReleaseFastMutex(&c->MmuLock);
	*Token = token;
	*WindowBase = base;
	*WindowSize = size;
	RecWrite(c, VCU_LEASE, s, LEASE_ACQUIRE, base, (ULONG)FbPa, FbBytes);
	return s;
}

static NTSTATUS NTAPI LeaseMap(PVOID ctx, ULONGLONG Token, ULONG Iova, const PFN_NUMBER *Pfn, ULONG Pages)
{
	DEVICE_CONTEXT *c = ctx;
	NTSTATUS s;

	ExAcquireFastMutex(&c->MmuLock);
	s = DisplayLeaseReady(c) ? MmuStatus(mmu_disp_map(&c->Mmu, Token, Iova, (const uint64_t *)Pfn, Pages)) :
				   STATUS_DEVICE_NOT_READY;
	ExReleaseFastMutex(&c->MmuLock);
	return s;
}

static VOID NTAPI LeaseUnmap(PVOID ctx, ULONGLONG Token, ULONG Iova, ULONG Pages)
{
	DEVICE_CONTEXT *c = ctx;

	ExAcquireFastMutex(&c->MmuLock);
	if (DisplayLeaseReady(c))
		mmu_disp_unmap(&c->Mmu, Token, Iova, Pages);
	ExReleaseFastMutex(&c->MmuLock);
}

static NTSTATUS NTAPI LeaseInvalidate(PVOID ctx, ULONGLONG Token, ULONG Iova, ULONG Bytes)
{
	DEVICE_CONTEXT *c = ctx;
	NTSTATUS s;

	ExAcquireFastMutex(&c->MmuLock);
	s = DisplayLeaseReady(c) ? MmuStatus(mmu_disp_invalidate(&c->Mmu, Token, Iova, Bytes)) :
				   STATUS_DEVICE_NOT_READY;
	ExReleaseFastMutex(&c->MmuLock);
	return s;
}

/* DISP was off under the lease and is back: the table again, before the
 * display translates with it. */
static BOOLEAN DisplayRestore(DEVICE_CONTEXT *c)
{
	int r;

	ExAcquireFastMutex(&c->MmuLock);
	if (c->MmuIrqLive)
		WdfInterruptAcquireLock(c->MmuIrq);
	r = mmu_restore(&c->Mmu);
	if (c->MmuIrqLive)
		WdfInterruptReleaseLock(c->MmuIrq);
	ExReleaseFastMutex(&c->MmuLock);
	RecWrite(c, VCU_IOMMU, MmuStatus(r), IO_EV_RESTORED, c->Mmu.pt_live, 1, c->Mmu.losses);
	return r == MMU_OK;
}

/* The display can call at its interrupt IRQL, where a lost table is only
 * reported. The sign bit closes admission, and the low bits account for
 * MMIO that is already in use. */
static NTSTATUS NTAPI LeasePorts(PVOID ctx, ULONGLONG Token, ULONG Ovl, BOOLEAN Translate)
{
	DEVICE_CONTEXT *c = ctx;
	LONG count = InterlockedCompareExchange(&c->DisplayPortCalls, 0, 0);

	while (count >= 0 && count < MAXLONG) {
		LONG observed = InterlockedCompareExchange(&c->DisplayPortCalls, count + 1, count);

		if (observed == count) {
			int r = mmu_disp_ports(&c->Mmu, Token, Ovl, Translate != FALSE);

			if (r == MMU_E_LOST && KeGetCurrentIrql() <= APC_LEVEL && DisplayRestore(c))
				r = mmu_disp_ports(&c->Mmu, Token, Ovl, Translate != FALSE);
			InterlockedDecrement(&c->DisplayPortCalls);
			return MmuStatus(r);
		}
		count = observed;
	}
	return STATUS_DEVICE_NOT_READY;
}

static void CloseDisplayPorts(DEVICE_CONTEXT *c)
{
	LARGE_INTEGER interval;

	interval.QuadPart = -10000;
	InterlockedOr(&c->DisplayPortCalls, DISPLAY_PORTS_CLOSED);
	while (InterlockedCompareExchange(&c->DisplayPortCalls, 0, 0) != DISPLAY_PORTS_CLOSED)
		KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static ULONG NTAPI LeaseFaults(PVOID ctx, ULONGLONG Token, PULONG LastIova)
{
	return mmu_disp_faults(&((DEVICE_CONTEXT *)ctx)->Mmu, Token, (uint32_t *)LastIova);
}

static VOID NTAPI LeaseRelease(PVOID ctx, ULONGLONG Token)
{
	DEVICE_CONTEXT *c = ctx;
	struct mmu_disp d;
	BOOLEAN mine;

	ExAcquireFastMutex(&c->MmuLock);
	d = c->Mmu.disp;
	mine = DisplayLeaseReady(c) && c->Mmu.owned && d.held && d.token == Token;
	if (mine)
		mmu_disp_release(&c->Mmu, Token);
	ExReleaseFastMutex(&c->MmuLock);
	if (mine && KeGetCurrentIrql() == PASSIVE_LEVEL)
		RecWrite(c, VCU_LEASE, STATUS_SUCCESS, LEASE_RELEASE, d.maps | d.unmaps << 16,
			 d.invalidates | d.timeouts << 16, (ULONG)d.faults | d.switches << 16);
}

static BOOLEAN EvtMmuIsr(WDFINTERRUPT irq, ULONG msg)
{
	UNREFERENCED_PARAMETER(msg);
	if (mmu_isr(&Ctx(WdfInterruptGetDevice(irq))->Mmu, KeQueryInterruptTime() / 10000) == MMU_ISR_NONE)
		return FALSE;
	WdfInterruptQueueWorkItemForIsr(irq);
	return TRUE;
}

/* The rest of the stock handler: everything out of the TLB
 * (mtk_iommu.c:1672), and the timer that ends a pause. */
static void MmuIrqWork(DEVICE_CONTEXT *c)
{
	ULONG pauses = 0, st1 = 0, va = 0;

	ExAcquireFastMutex(&c->MmuLock);
	if (c->MmuIrqLive) {
		(void)mmu_flush_all(&c->Mmu);
		if (c->Mmu.isr_paused)
			WdfTimerStart(c->MmuIrqTimer, WDF_REL_TIMEOUT_IN_MS(MMU_ISR_PAUSE_MS));
		if (c->MmuPauses != c->Mmu.isr_pauses) {
			pauses = c->MmuPauses = c->Mmu.isr_pauses;
			st1 = c->Mmu.last_st1;
			va = c->Mmu.last_va;
		}
	}
	ExReleaseFastMutex(&c->MmuLock);
	if (pauses && (pauses <= 8 || pauses % 64 == 0))
		RecWrite(c, VCU_IOMMU, STATUS_DEVICE_HARDWARE_ERROR, IO_EV_PAUSE, pauses, st1, va);
}

static VOID EvtMmuIrqWork(WDFINTERRUPT irq, WDFOBJECT device)
{
	UNREFERENCED_PARAMETER(irq);
	MmuIrqWork(Ctx((WDFDEVICE)device));
}

static VOID EvtMmuIrqTimer(WDFTIMER timer)
{
	DEVICE_CONTEXT *c = Ctx((WDFDEVICE)WdfTimerGetParentObject(timer));

	ExAcquireFastMutex(&c->MmuLock);
	if (c->MmuIrqLive) {
		WdfInterruptAcquireLock(c->MmuIrq);
		mmu_isr_resume(&c->Mmu);
		WdfInterruptReleaseLock(c->MmuIrq);
	}
	ExReleaseFastMutex(&c->MmuLock);
}

/* Before the interrupt is disconnected: its lock is not to be taken after. */
static void MmuIrqStop(DEVICE_CONTEXT *c)
{
	ExAcquireFastMutex(&c->MmuLock);
	c->MmuIrqLive = FALSE;
	ExReleaseFastMutex(&c->MmuLock);
	(void)WdfTimerStop(c->MmuIrqTimer, TRUE);
}

/* The tables, and the IOMMU's state as the firmware left it (read only).
 * Never fails the device: without them there is only no lease. */
static void MmuPrepare(DEVICE_CONTEXT *c, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	PHYSICAL_ADDRESS low, high, skip;
	ULONGLONG l1;
	ULONG off, i, seen = 0, first = 0, last = 0;
	PUCHAR va;
	struct mmu_boot *b = &c->Boot;

	if (!c->Regs[MMU_BLK_IOMMU] || !c->Regs[MMU_BLK_LARB0] || !c->Regs[MMU_BLK_LARB1])
		return;
	if (!c->Table) {
		low.QuadPart = 0;
		high.QuadPart = (LONGLONG)(MMU_TABLE_PA_LIMIT - 1);
		skip.QuadPart = 0;
		c->Table = MmAllocateContiguousMemorySpecifyCache(TABLE_BYTES, low, high, skip, MmWriteCombined);
		if (!c->Table) {
			RecWrite(c, VCU_IOMMU, STATUS_INSUFFICIENT_RESOURCES, IO_EV_NO_TABLE,
				 TABLE_BYTES, 0, 0);
			return;
		}
		c->TablePa = MmGetPhysicalAddress(c->Table);
	}
	l1 = ((ULONGLONG)c->TablePa.QuadPart + MMU_L1_BYTES - 1) & ~(ULONGLONG)(MMU_L1_BYTES - 1);
	off = (ULONG)(l1 - (ULONGLONG)c->TablePa.QuadPart);
	va = (PUCHAR)c->Table + off;
	/* Write-combined memory: whole aligned words only. */
	for (i = 0; i < 0x1000 / 4; i++)
		((volatile ULONG *)(va + MMU_L1_BYTES + L2_POOL * MMU_L2_BYTES))[i] = 0;
	mmu_core_init(&c->Mmu, &MmuOps, c, (volatile uint32_t *)va, l1, (volatile uint32_t *)(va + MMU_L1_BYTES),
		      l1 + MMU_L1_BYTES, L2_POOL, c->L2Of, c->L2Used, l1 + MMU_L1_BYTES + L2_POOL * MMU_L2_BYTES);
	mmu_snapshot(&c->Mmu, b);
	RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_BOOT, b->pt_base, b->ctrl,
		 (b->int_control0 & 0xffff) | b->int_main << 16);
	RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_BOOT_PORTS,
		 (b->port[0] & 0xffff) | b->port[1] << 16, (b->port[2] & 0xffff) | b->port[3] << 16, b->fault_st1);
	if (mmu_verdict(b) != MMU_VERDICT_OWN) {
		RecWrite(c, VCU_IOMMU, STATUS_DEVICE_BUSY, IO_EV_RUNNING, b->pt_base,
			 (b->port[0] & 1) | (b->port[1] & 1) << 1 | (b->port[2] & 1) << 2 | (b->port[3] & 1) << 3, 0);
		return;
	}
	/* The IOMMU's own interrupt only: the codecs' and GCE's stay
	 * unconnected until their power is ours. */
	for (i = 0; i < WdfCmResourceListGetCount(raw) && i < WdfCmResourceListGetCount(translated); i++) {
		PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);
		WDF_INTERRUPT_CONFIG cfg;
		WDFINTERRUPT irq;

		if (r->Type != CmResourceTypeInterrupt)
			continue;
		if (!seen++)
			first = r->u.Interrupt.Vector;
		last = r->u.Interrupt.Vector;
		if (r->u.Interrupt.Vector != IOMMU_GSIV)
			continue;
		WDF_INTERRUPT_CONFIG_INIT(&cfg, EvtMmuIsr, NULL);
		cfg.EvtInterruptWorkItem = EvtMmuIrqWork;
		cfg.InterruptRaw = r;
		cfg.InterruptTranslated = WdfCmResourceListGetDescriptor(translated, i);
		if (NT_SUCCESS(WdfInterruptCreate(c->Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, &irq))) {
			c->MmuIrq = irq;
			c->MmuMine = TRUE;
		}
		break;
	}
	if (!c->MmuMine)
		RecWrite(c, VCU_IOMMU, STATUS_NOT_FOUND, IO_EV_NO_IRQ, seen, first, last);
}

/* BufferLock also covers the IOMMU's D0 admission and service handover. */
static int DropBuffers(DEVICE_CONTEXT *c);
static NTSTATUS EvtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	DEVICE_CONTEXT *c = Ctx(device);
	BOOLEAN was, dmaReady;
	int r, cleanup = 0;
	NTSTATUS power;

	UNREFERENCED_PARAMETER(previous);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	power = c->PowerToken ? SpmParent(c, TRUE) : STATUS_SUCCESS;
	if (power != STATUS_SUCCESS || !c->MmuMine) {
		KeReleaseMutex(&c->BufferLock, FALSE);
		return power;
	}
	ExAcquireFastMutex(&c->MmuLock);
	was = c->Mmu.owned != 0;
	r = was ? mmu_restore(&c->Mmu) : mmu_take(&c->Mmu, &c->Boot);
	if (r == MMU_OK && !c->SurpriseRemoved)
		InterlockedCompareExchange(&c->DisplayPortCalls, 0, DISPLAY_PORTS_CLOSED);
	ExReleaseFastMutex(&c->MmuLock);
	if (r == MMU_OK && c->BuffersPending)
		cleanup = DropBuffers(c);
	dmaReady = c->DmaReady = r == MMU_OK && !cleanup && c->ParentHeld;
	KeReleaseMutex(&c->BufferLock, FALSE);

	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	c->CodecReady = FALSE;
	if (dmaReady && !c->Codec.faulted)
		for (ULONG i = 0; i < CODEC_ENGINES; i++)
			VcuIrqReset(&c->CodecIrq[i]);
	KeReleaseMutex(&c->CodecLock, FALSE);
	if (cleanup)
		RecWrite(c, VCU_SERVICE, STATUS_DEVICE_NOT_READY, 0, 0, (ULONG)cleanup, 0);
	if (!was)
		RecWrite(c, VCU_IOMMU, MmuStatus(r), IO_EV_TAKEN, mmu_ttbr(c->Mmu.l1_pa), c->Mmu.pt_live, L2_POOL);
	else
		RecWrite(c, VCU_IOMMU, MmuStatus(r), IO_EV_RESTORED, c->Mmu.pt_live, 0, c->Mmu.losses);
	return MmuStatus(r);
}

static NTSTATUS EvtCodecInterruptsStarted(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	DEVICE_CONTEXT *c = Ctx(device);

	UNREFERENCED_PARAMETER(previous);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	c->CodecReady = c->DmaReady && !c->Codec.faulted && !c->SurpriseRemoved;
	KeReleaseMutex(&c->BufferLock, FALSE);
	KeReleaseMutex(&c->CodecLock, FALSE);
	ExAcquireFastMutex(&c->MmuLock);
	c->MmuIrqLive = c->MmuIrq && c->Mmu.owned;
	ExReleaseFastMutex(&c->MmuLock);
	MmuIrqWork(c);	/* one that came before this */
	return STATUS_SUCCESS;
}

static NTSTATUS EvtCodecInterruptsStopping(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
	DEVICE_CONTEXT *c = Ctx(device);
	BOOLEAN settled;
	LARGE_INTEGER wait;

	UNREFERENCED_PARAMETER(target);
	/* The decode in progress ends first, as before a sleep of the stock
	 * kernel (mtk_vcodec_dec_drv.c:396). It holds SessionLock. */
	wait.QuadPart = -(LONGLONG)VDEC_SETTLE_MS * 10000;
	settled = KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, &wait) == STATUS_SUCCESS;
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	c->CodecReady = c->DmaReady = FALSE;
	KeReleaseMutex(&c->BufferLock, FALSE);
	GceCancel(c, FALSE, FALSE);
	CloseCodecIrqs(c);
	KeReleaseMutex(&c->CodecLock, FALSE);
	if (settled)
		KeReleaseMutex(&c->SessionLock, FALSE);
	MmuIrqStop(c);
	return STATUS_SUCCESS;
}

static NTSTATUS StopMmu(DEVICE_CONTEXT *c)
{
	BOOLEAN owned;
	NTSTATUS s;

	ExAcquireFastMutex(&c->MmuLock);
	owned = c->Mmu.owned != 0;
	s = owned && !c->ParentHeld ? STATUS_DEVICE_NOT_READY : MmuStatus(mmu_drop(&c->Mmu));
	ExReleaseFastMutex(&c->MmuLock);
	if (owned)
		RecWrite(c, VCU_IOMMU, s, IO_EV_STOP, c->Mmu.faults, c->Mmu.last_st1, c->Mmu.last_va);
	return s;
}

static NTSTATUS EvtD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
	DEVICE_CONTEXT *c = Ctx(device);
	BOOLEAN final;
	NTSTATUS s;

	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	c->DmaReady = FALSE;
	KeReleaseMutex(&c->BufferLock, FALSE);
	/* A shutdown ends in D3Final too, with the display still scanning out
	 * of its window: while it has the lease the table and the ports stay,
	 * as over a sleep. A removal waits for it (EvtQueryStopRemove). */
	ExAcquireFastMutex(&c->MmuLock);
	final = target == WdfPowerDeviceD3Final && !(c->Mmu.owned && c->Mmu.disp.held && c->LeaseRefs);
	if (final)
		InterlockedOr(&c->DisplayPortCalls, DISPLAY_PORTS_CLOSED);
	ExReleaseFastMutex(&c->MmuLock);
	if (final)
		CloseDisplayPorts(c);
	if (InterlockedCompareExchange(&c->SurpriseRemoved, 0, 0)) {
		c->D0StopStatus = STATUS_DEVICE_REMOVED;
		return c->D0StopStatus;
	}
	s = CodecStatus(CodecTransition(c, CodecDrain, CODEC_VDEC, 0, 0));
	if (s == STATUS_SUCCESS) {
		/* Finish the last hardware accesses before dropping DISP. */
		KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
		KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
		if (final)
			s = StopMmu(c);
		if (s == STATUS_SUCCESS && c->ParentHeld)
			s = SpmParent(c, FALSE);
		KeReleaseMutex(&c->BufferLock, FALSE);
		KeReleaseMutex(&c->SessionLock, FALSE);
	}
	c->D0StopStatus = s;
	return s;
}

/* The framework has stopped the hardware by ReleaseHardware. If D0
 * exit could not detach the table, keep everything DMA could still see. */
static NTSTATUS MmuRelease(DEVICE_CONTEXT *c)
{
	CloseDisplayPorts(c);
	MmuIrqStop(c);
	c->MmuIrq = NULL;
	ExAcquireFastMutex(&c->MmuLock);
	if (c->Mmu.owned) {
		c->RetainDma = TRUE;
		c->Mmu.owned = 0;
	}
	ExReleaseFastMutex(&c->MmuLock);

	c->MmuMine = FALSE;
	for (ULONG i = 0; i < MMU_BLKS; i++) {
		if (c->Regs[i])
			MmUnmapIoSpace(c->Regs[i], VCU_REGISTER_BYTES);
		c->Regs[i] = NULL;
	}
	if (c->Table && !c->RetainDma && !InterlockedCompareExchange(&c->LeaseRefs, 0, 0)) {
		MmFreeContiguousMemorySpecifyCache(c->Table, TABLE_BYTES, MmWriteCombined);
		c->Table = NULL;
	}
	return c->RetainDma ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;
}

/* The display holds the lease's interface from another device stack: the
 * device stays while it does. */
static NTSTATUS EvtQueryStopRemove(WDFDEVICE device)
{
	DEVICE_CONTEXT *c = Ctx(device);

	return c->Service || InterlockedCompareExchange(&c->LeaseRefs, 0, 0) ?
		STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

static VOID EvtSurpriseRemoval(WDFDEVICE device)
{
	DEVICE_CONTEXT *c = Ctx(device);

	InterlockedExchange(&c->SurpriseRemoved, 1);
	InterlockedOr(&c->DisplayPortCalls, DISPLAY_PORTS_CLOSED);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	c->CodecReady = FALSE;
	GceCancel(c, TRUE, TRUE);
	CloseCodecIrqs(c);
	KeReleaseMutex(&c->CodecLock, FALSE);
}

static VOID EvtDeviceCleanup(WDFOBJECT device)
{
	DEVICE_CONTEXT *c = Ctx(device);

	if (c->Table && !c->RetainDma && !c->Mmu.owned) {
		MmFreeContiguousMemorySpecifyCache(c->Table, TABLE_BYTES, MmWriteCombined);
		c->Table = NULL;
	}
}

/* Under BufferLock, in any process: a driver buffer out of the service's
 * address space, before its pages are freed and before the service goes. */
static void UnmapView(DEVICE_CONTEXT *c, VCU_BUFFER *b)
{
	KAPC_STATE apc;

	if (!b->Native || !b->User)
		return;
	KeStackAttachProcess(c->ServiceProcess, &apc);
	MmUnmapLockedPages((PVOID)(ULONG_PTR)b->User, b->Pages);
	KeUnstackDetachProcess(&apc);
	b->User = 0;
}

/* mtkvcu owns the DMA address space. The daemon only supplies its own
 * writable pages. Never accept a physical page number or choose a mapping
 * from a caller-provided register address. */
static void UnlockBuffer(DEVICE_CONTEXT *c, VCU_BUFFER *b)
{
	if (b->Native) {
		UnmapView(c, b);
		MmFreePagesFromMdl(b->Pages);
		ExFreePool(b->Pages);
	} else {
		MmUnlockPages(b->Pages);
		IoFreeMdl(b->Pages);
	}
	RtlZeroMemory(b, sizeof(*b));
}

static int PinBuffer(DEVICE_CONTEXT *c, VCU_BUFFER *b, struct mem_obj *m, int physical)
{
	PMDL mdl;
	int r;
	ULONG pages;
	ULONGLONG iova = 0;

	if (!m->len || m->len > (physical ? PAGE_SIZE : MMU_CODEC_BYTES) || !m->va ||
	    (m->va & (PAGE_SIZE - 1)) || m->va > (ULONG_PTR)MmHighestUserAddress - m->len || m->pa || m->iova)
		return VCU_E_INVAL;
	pages = BYTES_TO_PAGES(m->len);
	mdl = IoAllocateMdl((PVOID)(ULONG_PTR)m->va, pages * PAGE_SIZE, FALSE, FALSE, NULL);
	if (!mdl)
		return -12;
	__try {
		MmProbeAndLockPages(mdl, UserMode, IoModifyAccess);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		IoFreeMdl(mdl);
		return VCU_E_FAULT;
	}
	KeFlushIoBuffers(mdl, FALSE, TRUE);
	b->Pages = mdl;
	b->User = m->va;
	b->Count = pages;
	b->Bytes = m->len;
	if (physical) {
		r = GceMapScratch(c, b);
		if (r)
			UnlockBuffer(c, b);
		else
			m->pa = b->Pa;
		return r;
	}
	ExAcquireFastMutex(&c->MmuLock);
	r = mmu_codec_map(&c->Mmu, (const uint64_t *)MmGetMdlPfnArray(mdl), pages, &iova);
	ExReleaseFastMutex(&c->MmuLock);
	if (r) {
		/* An unconfirmed TLB flush retains the pin until PT_BASE is cleared. */
		if (r != MMU_E_TIMEOUT)
			UnlockBuffer(c, b);
		return r == MMU_E_TIMEOUT ? VCU_E_TIMEDOUT : -12;
	}
	b->Iova = iova;
	m->iova = iova;
	return 0;
}

static int UnpinBuffer(DEVICE_CONTEXT *c, VCU_BUFFER *b)
{
	int r = MMU_OK;

	if (c->RetainDma || (c->Mmu.owned && c->SurpriseRemoved))
		return VCU_E_PERM;
	if (b->GceUses)
		return VCU_GCE_BUSY;
	if (b->Pa) {
		PHYSICAL_ADDRESS logical;

		logical.QuadPart = b->Pa;
		c->Gce.Adapter->DmaOperations->FreeCommonBuffer(c->Gce.Adapter, PAGE_SIZE, logical,
							       b->Scratch, b->Scratch == b->SystemVa);
	} else if (c->Mmu.owned) {
		if (!c->ParentHeld || !b->Iova)
			return VCU_E_PERM;
		ExAcquireFastMutex(&c->MmuLock);
		if (b->Uncertain && c->Mmu.routed[MMU_CODEC_VDEC])
			r = MMU_E_BUSY;
		else
			r = b->Native ? mmu_vdec_unmap(&c->Mmu, b->Iova, b->Count) :
					mmu_codec_unmap(&c->Mmu, b->Iova, b->Count);
		ExReleaseFastMutex(&c->MmuLock);
	}
	if (r)
		return r == MMU_E_TIMEOUT ? VCU_E_TIMEDOUT : VCU_E_PERM;
	UnlockBuffer(c, b);
	return 0;
}

static int DropBuffers(DEVICE_CONTEXT *c)
{
	int failure = 0;
	int routed;

	ExAcquireFastMutex(&c->MmuLock);
	routed = mmu_codec_routed(&c->Mmu);
	ExReleaseFastMutex(&c->MmuLock);
	if (routed || c->RetainDma) {
		c->BuffersPending = TRUE;
		return VCU_E_PERM;
	}

	for (ULONG i = 0; i < RTL_NUMBER_OF(c->Buffers); ++i) {
		if (c->Buffers[i].Pages) {
			int r = UnpinBuffer(c, &c->Buffers[i]);

			if (r && !failure)
				failure = r;
		}
	}
	c->BuffersPending = failure != 0;
	return failure;
}

/* Called with BufferLock. Keep a retired allocation through the last GCE
 * packet, a picture its session left behind and an IOMMU invalidation
 * that did not complete (no Iova). */
static void ReapVdecBuffers(DEVICE_CONTEXT *c)
{
	for (ULONG i = MTKVCU_SERVICE_BUFFERS; i < VCU_BUFFERS; ++i) {
		VCU_BUFFER *b = &c->Buffers[i];

		if (b->Retired && !b->GceUses)
			(void)UnpinBuffer(c, b);
	}
}

static void RetireVdecBuffers(DEVICE_CONTEXT *c, WDFFILEOBJECT owner, BOOLEAN uncertain)
{
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	for (ULONG i = MTKVCU_SERVICE_BUFFERS; i < VCU_BUFFERS; ++i) {
		VCU_BUFFER *b = &c->Buffers[i];

		if (b->Owner == owner) {
			b->Owner = NULL;
			b->Retired = TRUE;
			b->Uncertain |= uncertain;
		}
	}
	ReapVdecBuffers(c);
	KeReleaseMutex(&c->BufferLock, FALSE);
}

/* The session owns the index and prevents close or reuse while the caller
 * copies data. Only the codec IOMMU sees these pages. */
static NTSTATUS VdecBuffer(DEVICE_CONTEXT *c, WDFFILEOBJECT owner, USHORT *index, ULONG bytes, VCU_BUFFER **out)
{
	NTSTATUS s = STATUS_DEVICE_NOT_READY;
	PHYSICAL_ADDRESS low = {0}, high = {0}, skip = {0};
	VCU_BUFFER *b;
	ULONG i;
	int r;

	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (!c->DmaReady || !c->Mmu.owned || !c->ParentHeld || c->RetainDma || c->SurpriseRemoved)
		goto done;
	if (*index) {
		b = &c->Buffers[*index - 1];
		if (b->GceUses) {
			s = STATUS_DEVICE_BUSY;
			goto done;
		}
		if (b->Bytes >= bytes)
			goto use;
		r = UnpinBuffer(c, b);
		if (r) {
			s = r == VCU_E_TIMEDOUT ? STATUS_IO_TIMEOUT : STATUS_DEVICE_NOT_READY;
			goto done;
		}
		*index = 0;
	}
	ReapVdecBuffers(c);
	s = STATUS_INSUFFICIENT_RESOURCES;
	for (i = MTKVCU_SERVICE_BUFFERS; i < VCU_BUFFERS; ++i)
		if (!c->Buffers[i].Pages)
			break;
	if (i == VCU_BUFFERS)
		goto done;

	b = &c->Buffers[i];
	high.QuadPart = MMU_PA_LIMIT - 1;
	b->Pages = MmAllocatePagesForMdlEx(low, high, skip, bytes, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
	if (!b->Pages)
		goto done;
	b->Native = TRUE;
	b->Owner = owner;
	b->Count = BYTES_TO_PAGES(bytes);
	b->Bytes = bytes;
	b->SystemVa = MmGetSystemAddressForMdlSafe(b->Pages, NormalPagePriority | MdlMappingNoExecute);
	if (!b->SystemVa) {
		UnlockBuffer(c, b);
		goto done;
	}
	ExAcquireFastMutex(&c->MmuLock);
	r = mmu_vdec_map(&c->Mmu, (const uint64_t *)MmGetMdlPfnArray(b->Pages), b->Count, &b->Iova);
	ExReleaseFastMutex(&c->MmuLock);
	if (r) {
		if (r == MMU_E_TIMEOUT) {
			b->Retired = TRUE;
			b->Owner = NULL;
			s = STATUS_IO_TIMEOUT;
		} else {
			UnlockBuffer(c, b);
		}
		goto done;
	}
	*index = (USHORT)(i + 1);
use:
	*out = b;
	s = STATUS_SUCCESS;
done:
	KeReleaseMutex(&c->BufferLock, FALSE);
	return s;
}

/* A picture's buffer for the stock files, which map what a message names by
 * its IO address (libvpudv3a_vcodec.so 0x12740, mtk_vcu.c:2351). One view of
 * the whole buffer, cached as the driver's own is. */
static NTSTATUS MapBuffer(DEVICE_CONTEXT *c, WDFREQUEST request, struct mtkvcu_map *map)
{
	const ULONGLONG iova = mmu_codec_address(map->offset);
	NTSTATUS s = STATUS_INVALID_PARAMETER;

	if (WdfRequestGetRequestorMode(request) != UserMode)
		return STATUS_ACCESS_DENIED;
	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return STATUS_INVALID_DEVICE_STATE;
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (WdfRequestGetFileObject(request) != c->Service || PsGetCurrentProcess() != c->ServiceProcess)
		s = STATUS_ACCESS_DENIED;
	for (ULONG i = MTKVCU_SERVICE_BUFFERS; s == STATUS_INVALID_PARAMETER && map->len && i < VCU_BUFFERS; ++i) {
		VCU_BUFFER *b = &c->Buffers[i];

		if (!b->Iova || b->Retired ||
		    !mmu_codec_inside(b->Iova, (ULONGLONG)b->Count * PAGE_SIZE, iova, map->len))
			continue;
		if (!b->User) {
			__try {
				b->User = (ULONG_PTR)MmMapLockedPagesSpecifyCache(b->Pages, UserMode, MmCached, NULL,
										 FALSE, NormalPagePriority);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				b->User = 0;
			}
		}
		s = b->User ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
		map->va = b->User + (iova - b->Iova);
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
	return s;
}

/* The buffer that holds the range, the service's or a picture's, all of it,
 * as the stock driver does (mtk_vcodec_mem.c:668, 707). */
static int32_t VcuCacheCall(DEVICE_CONTEXT *c, WDFFILEOBJECT service, const struct mtkvcu_call *call)
{
	const BOOLEAN all = call->cmd == VCU_CACHE_FLUSH_ALL;
	int result = all ? 0 : VCU_E_INVAL;
	struct mem_obj m;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return VCU_E_PERM;
	RtlCopyMemory(&m, call->arg, sizeof(m));
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (service != c->Service)
		result = VCU_E_PERM;
	for (ULONG i = 0; result != VCU_E_PERM && i < VCU_BUFFERS; ++i) {
		VCU_BUFFER *b = &c->Buffers[i];

		if (!b->Iova || b->Retired ||
		    (!all && !mmu_codec_inside(b->Iova, (ULONGLONG)b->Count * PAGE_SIZE,
					       mmu_codec_address(m.iova), m.len)))
			continue;
		KeFlushIoBuffers(b->Pages, call->cmd == VCU_CACHE_INVALIDATE_BUFF, TRUE);
		result = 0;
		if (!all)
			break;
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
	return result;
}

static int32_t VcuBufferCall(DEVICE_CONTEXT *c, WDFFILEOBJECT service, struct mtkvcu_call *call)
{
	struct mem_obj m;
	int physical = call->cmd == VCU_PA_ALLOCATION || call->cmd == VCU_PA_FREE;
	int alloc = call->cmd == VCU_MVA_ALLOCATION || call->cmd == VCU_UBE_MVA_ALLOCATION ||
		    call->cmd == VCU_PA_ALLOCATION;
	int result = alloc ? -12 : VCU_E_INVAL;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return VCU_E_PERM;
	RtlCopyMemory(&m, call->arg, sizeof(m));
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (service != c->Service || !c->DmaReady || !c->Mmu.owned || !c->ParentHeld ||
	    (physical && !c->SetGceClocks)) {
		result = VCU_E_PERM;
		goto done;
	}
	for (ULONG i = 0; i < MTKVCU_SERVICE_BUFFERS; ++i) {
		VCU_BUFFER *b = &c->Buffers[i];

		if (alloc) {
			if (b->Pages)
				continue;
			result = PinBuffer(c, b, &m, physical);
			if (b->Pages)
				b->Owner = service;
			break;
		}
		if (!b->Pages || b->Owner != service || physical != (b->Pa != 0) ||
		    (physical ? m.pa != b->Pa : !b->Iova || m.iova != b->Iova))
			continue;
		if (m.va == b->User) {
			result = UnpinBuffer(c, b);
			if (!result)
				RtlZeroMemory(&m, sizeof(m));
		}
		break;
	}
	if (!result)
		RtlCopyMemory(call->arg, &m, sizeof(m));
done:
	KeReleaseMutex(&c->BufferLock, FALSE);
	return result;
}

/* The service's calls. */
static int32_t VcuCall(DEVICE_CONTEXT *c, WDFFILEOBJECT service, struct mtkvcu_call *call)
{
	struct share_obj *obj = (struct share_obj *)call->arg;
	int r;

	switch (call->cmd) {
	case VCU_MVA_ALLOCATION:
	case VCU_UBE_MVA_ALLOCATION:
	case VCU_PA_ALLOCATION:
	case VCU_PA_FREE:
	case VCU_MVA_FREE:
	case VCU_UBE_MVA_FREE:
		return VcuBufferCall(c, service, call);
	case VCU_CACHE_FLUSH_BUFF:
	case VCU_CACHE_INVALIDATE_BUFF:
	case VCU_CACHE_FLUSH_ALL:
		return VcuCacheCall(c, service, call);
	case VCU_GCE_WAIT_CALLBACK: {
		struct gce_obj wait;

		RtlCopyMemory(&wait, call->arg, sizeof(wait));
		return GceWait(c, service, &wait);
	}
	}
	switch (VCU_IOC_NR(call->cmd)) {
	case VCU_IOC_NR(VCU_SET_OBJECT):
		if (call->cmd != VCU_SET_OBJECT)
			return VCU_E_INVAL;
		r = vcu_core_set(&c->Core, obj);
		if (!r && obj->id == IPI_VCU_INIT && c->Core.run_seen == 1) {
			const struct vcu_run_msg *m = &c->Core.run;
			ULONG fw = 0;

			RtlCopyMemory(&fw, m->fw_ver, sizeof(fw));
			c->Hellos++;
			RecWrite(c, VCU_HELLO, STATUS_SUCCESS, fw, m->dec_capability, m->enc_capability, c->Hellos);
		}
		return r;
	case VCU_IOC_NR(VCU_GET_OBJECT):
		if (call->cmd != VCU_GET_OBJECT)
			return VCU_E_INVAL;
		return vcu_core_get(&c->Core, obj);
	case 11: /* VCU_GET_LOG: the daemon's log thread waits here for good */
		KeWaitForSingleObject(&c->Never, Executive, UserMode, TRUE, NULL);
		return VCU_E_INTR;
	case 12: /* VCU_SET_LOG */
		return 0;
	default:
		return VCU_GCE_OFFLINE;
	}
}

/* Both under BufferLock: no pages stay locked for a service that is gone. */
static NTSTATUS TakeShmem(DEVICE_CONTEXT *c, WDFFILEOBJECT service, const struct mtkvcu_shmem *s)
{
	PMDL mdl;
	PVOID kva;

	if (service != c->Service || c->ShmemMdl)
		return STATUS_INVALID_DEVICE_STATE;
	if (!s->va || !s->len || s->len > VCU_SHMEM_SIZE || (s->va & (PAGE_SIZE - 1)))
		return STATUS_INVALID_PARAMETER;
	mdl = IoAllocateMdl((PVOID)(ULONG_PTR)s->va, (ULONG)s->len, FALSE, FALSE, NULL);
	if (!mdl)
		return STATUS_INSUFFICIENT_RESOURCES;
	__try {
		MmProbeAndLockPages(mdl, UserMode, IoWriteAccess);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		IoFreeMdl(mdl);
		return STATUS_ACCESS_VIOLATION;
	}
	kva = MmGetSystemAddressForMdlSafe(mdl, (ULONG)NormalPagePriority | MdlMappingNoExecute);
	if (!kva) {
		MmUnlockPages(mdl);
		IoFreeMdl(mdl);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	c->ShmemMdl = mdl;
	vcu_core_set_shmem(&c->Core, kva, s->len, s->va);
	return STATUS_SUCCESS;
}

static void DropShmem(DEVICE_CONTEXT *c)
{
	if (!c->ShmemMdl)
		return;
	vcu_core_set_shmem(&c->Core, NULL, 0, 0);
	MmUnlockPages(c->ShmemMdl);
	IoFreeMdl(c->ShmemMdl);
	c->ShmemMdl = NULL;
}

static BOOLEAN VdecRegResourcesReady(const DEVICE_CONTEXT *c)
{
	for (ULONG i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; ++i)
		if (!c->VdecCpuRegs[i])
			return FALSE;
	return TRUE;
}

/* VDEC word accesses from the service's CPU. The register pages are
 * kernel mappings of VCU0 resources. Hold the codec and buffer locks
 * through the transfer to serialize it with power-down and service
 * handover. The table lock protects the VDEC larb's verified DMA route. */
static NTSTATUS VdecReg32(DEVICE_CONTEXT *c, WDFREQUEST request, struct mtkvcu_vdec_reg32 *reg)
{
	NTSTATUS s = STATUS_DEVICE_NOT_READY;
	int page = -1;

	if (reg->op > MTKVCU_VDEC_REG_WRITE || reg->reserved ||
	    (reg->op != MTKVCU_VDEC_REG_WRITE && reg->value) ||
	    (reg->op == MTKVCU_VDEC_REG_QUERY && reg->offset))
		return STATUS_INVALID_PARAMETER;
	if (reg->op != MTKVCU_VDEC_REG_QUERY) {
		page = vcu_vdec_mmio_access(reg->offset, reg->op == MTKVCU_VDEC_REG_WRITE, reg->value);
		if (page < 0) {
			if (!InterlockedExchange(&c->RegRefused, 1))
				RecWrite(c, VCU_DECODE, STATUS_ACCESS_DENIED, VDEC_EV_REFUSED, reg->offset, reg->op,
					 reg->value);
			return STATUS_ACCESS_DENIED;
		}
	}
	if (WdfRequestGetRequestorMode(request) != UserMode)
		return STATUS_ACCESS_DENIED;
	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return STATUS_INVALID_DEVICE_STATE;

	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (WdfRequestGetFileObject(request) != c->Service || PsGetCurrentProcess() != c->ServiceProcess) {
		s = STATUS_ACCESS_DENIED;
		goto done;
	}
	if (c->SurpriseRemoved)
		goto done;
	if (reg->op == MTKVCU_VDEC_REG_QUERY) {
		if (!VdecRegResourcesReady(c))
			goto done;
		/* Negotiation does not touch the powered register block. */
		reg->value = MTKVCU_VDEC_REG_ABI;
		s = STATUS_SUCCESS;
		goto done;
	}
	if (!c->CodecReady || !c->DmaReady || !c->ParentHeld || c->Codec.faulted ||
	    c->Gce.Unsafe || c->Core.run_seen != 1 || !c->VdecCpuRegs[page] ||
	    !c->Codec.island[CODEC_VDEC].active_owner)
		goto done;
	if (GceEngineBusy(c, CODEC_VDEC)) {
		s = STATUS_DEVICE_BUSY;
		goto done;
	}

	ExAcquireFastMutex(&c->MmuLock);
	if (c->Mmu.owned && c->Mmu.routed[MMU_CODEC_VDEC]) {
		volatile ULONG *p = (volatile ULONG *)(c->VdecCpuRegs[page] +
			(reg->offset & (VCU_REGISTER_BYTES - 1)));

		if (reg->op == MTKVCU_VDEC_REG_READ)
			reg->value = READ_REGISTER_ULONG(p);
		else
			WRITE_REGISTER_ULONG(p, reg->value);
		s = STATUS_SUCCESS;
	}
	ExReleaseFastMutex(&c->MmuLock);
done:
	KeReleaseMutex(&c->BufferLock, FALSE);
	KeReleaseMutex(&c->CodecLock, FALSE);
	return s;
}

static BOOLEAN HasFileRef(WDFFILEOBJECT file, PCUNICODE_STRING ref)
{
	PUNICODE_STRING name = file ? WdfFileObjectGetFileName(file) : NULL;

	return name && RtlEqualUnicodeString(name, ref, TRUE);
}

static void DecoderLock(void *ctx)
{
	ExAcquireFastMutex(&((DEVICE_CONTEXT *)ctx)->DecoderLock);
}

static void DecoderUnlock(void *ctx)
{
	ExReleaseFastMutex(&((DEVICE_CONTEXT *)ctx)->DecoderLock);
}

static void SessionPause(void *ctx)
{
	LARGE_INTEGER delay;
	UNREFERENCED_PARAMETER(ctx);
	delay.QuadPart = -10000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static int DecoderGet(void *ctx, uint32_t id, unsigned core, int powerOnly)
{
	return core == MTK_VDEC_CORE ? CodecTransition(ctx, CodecGet, CODEC_VDEC, id, powerOnly) : VCU_E_INVAL;
}

static int DecoderPut(void *ctx, uint32_t id, unsigned core, int powerOnly)
{
	return core == MTK_VDEC_CORE ? CodecTransition(ctx, CodecPut, CODEC_VDEC, id, powerOnly) : VCU_E_INVAL;
}

static int EncoderGet(void *ctx, uint32_t id, unsigned core)
{
	return core == MTK_VENC_CORE_0 ? CodecTransition(ctx, CodecGet, CODEC_VENC, id, 0) : VCU_E_INVAL;
}

static int EncoderPut(void *ctx, uint32_t id, unsigned core)
{
	return core == MTK_VENC_CORE_0 ? CodecTransition(ctx, CodecPut, CODEC_VENC, id, 0) : VCU_E_INVAL;
}

static void EncoderLock(void *ctx)
{
	ExAcquireFastMutex(&((DEVICE_CONTEXT *)ctx)->EncoderLock);
}

static void EncoderUnlock(void *ctx)
{
	ExReleaseFastMutex(&((DEVICE_CONTEXT *)ctx)->EncoderLock);
}

static int DecoderWait(void *ctx, uint32_t owner, unsigned core, unsigned timeoutMs)
{
	DEVICE_CONTEXT *c = ctx;
	uint32_t status;

	return core == MTK_VDEC_CORE ? VcuIrqWait(&c->CodecIrq[CODEC_VDEC], owner, timeoutMs, &status) : -1;
}

static int EncoderWait(void *ctx, uint32_t owner, unsigned core, unsigned timeoutMs, uint32_t *status)
{
	DEVICE_CONTEXT *c = ctx;

	return core == MTK_VENC_CORE_0 ? VcuIrqWait(&c->CodecIrq[CODEC_VENC], owner, timeoutMs, status) : -1;
}

static const struct vdec_core_ops DecoderOps = {
	DecoderGet, DecoderPut, DecoderWait, DecoderLock, DecoderUnlock, SessionPause
};

static const struct venc_core_ops EncoderOps = {
	EncoderGet, EncoderPut, EncoderWait, EncoderLock, EncoderUnlock, SessionPause
};

static BOOLEAN CanOpenCodec(DEVICE_CONTEXT *c)
{
	BOOLEAN ready;

	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	ready = c->DmaReady && c->Service && c->ShmemMdl && c->Mmu.owned && !c->SurpriseRemoved &&
		c->Core.run_seen == 1 && CodecDmaReady(c);
	KeReleaseMutex(&c->BufferLock, FALSE);
	return ready;
}

/* Under SessionLock: the daemon did not answer, or is gone. IPI
 * acknowledgements are shared within the service, so a late one could
 * match another send: no more decodes on it. As the stock kernel does
 * (mtk_vcu.c:652), end it; the service control manager starts it again. */
static void DecoderBlock(DEVICE_CONTEXT *c)
{
	HANDLE process;

	if (c->DecoderBlocked)
		return;
	c->DecoderBlocked = TRUE;
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (c->ServiceProcess && c->ServiceProcess != PsGetCurrentProcess() &&
	    NT_SUCCESS(ObOpenObjectByPointer(c->ServiceProcess, OBJ_KERNEL_HANDLE, NULL, PROCESS_ALL_ACCESS,
					     *PsProcessType, KernelMode, &process))) {
		(void)ZwTerminateProcess(process, STATUS_IO_TIMEOUT);
		(void)ZwClose(process);
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
}

static NTSTATUS OpenDecoder(DEVICE_CONTEXT *c, WDFFILEOBJECT file, const MTK_VDEC_OPEN_IN *o)
{
	VCU_SESSION *slot = NULL;
	NTSTATUS s = STATUS_DEVICE_NOT_READY;
	int r;

	if ((o->Codec != VDEC_H264 && o->Codec != VDEC_H265 && o->Codec != VDEC_VP9) ||
	    o->Planes != 2 || !o->Width || !o->Height || o->Width > VDEC_MAX_SIDE || o->Height > VDEC_MAX_SIDE ||
	    o->reserved[0] || o->reserved[1] || o->reserved[2] || o->reserved[3])
		return STATUS_INVALID_PARAMETER;
	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return STATUS_INVALID_DEVICE_STATE;
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	if (!file || c->DecoderBlocked || !CanOpenCodec(c))
		goto out;
	for (ULONG i = 0; i < RTL_NUMBER_OF(c->Sessions); ++i) {
		if (c->Sessions[i].File == file) {
			s = STATUS_DEVICE_BUSY;
			goto out;
		}
		if (!c->Sessions[i].File && !slot)
			slot = &c->Sessions[i];
	}
	if (!slot) {
		s = STATUS_INSUFFICIENT_RESOURCES;
		goto out;
	}
	RtlZeroMemory(slot, sizeof(*slot));
	r = vdec_inst_open(&c->Decoder, &slot->Instance, o->Codec, o->Planes, VDEC_COMMAND_MS);
	if (r) {
		if (slot->Instance.id) {
			if (r != VDEC_E_DECODE)
				DecoderBlock(c);
			(void)CodecTransition(c, CodecDrop, CODEC_VDEC, slot->Instance.id, 0);
		}
		s = r == VCU_E_TIMEDOUT ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR;
		goto out;
	}
	slot->Instance.firmware_releases = 1;
	slot->File = file;
	slot->Process = PsGetCurrentProcess();
	ObReferenceObject(slot->Process);
	slot->Width = o->Width;
	slot->Height = o->Height;
	s = STATUS_SUCCESS;
out:
	KeReleaseMutex(&c->SessionLock, FALSE);
	return s;
}

/* The service describes the actual layout. Keep it with each queued
 * picture so a sequence change cannot reinterpret an older output. */
static NTSTATUS VdecLayout(VCU_SESSION *slot)
{
	struct vdec_pic_info p;
	struct vdec_rect crop;
	uint32_t dpb;
	MTK_VDEC_LAYOUT *l = &slot->Layout;

	if (vdec_inst_pic(&slot->Instance, &p, &crop, &dpb) || !p.pic_w || !p.pic_h ||
	    p.pic_w > VDEC_MAX_SIDE || p.pic_h > VDEC_MAX_SIDE ||
	    p.buf_w < p.pic_w || p.buf_h < p.pic_h ||
	    p.buf_w > VDEC_MAX_SIDE + 512 || p.buf_h > VDEC_MAX_SIDE + 512 ||
	    !p.fb_sz[0] || !p.fb_sz[1] || p.fb_sz[0] >= VDEC_MAX_FRAME_BYTES ||
	    p.fb_sz[1] > VDEC_MAX_FRAME_BYTES - ROUND_TO_PAGES(p.fb_sz[0]) ||
	    !p.fourcc || (p.bitdepth != 8 && p.bitdepth != 10) || dpb > DEC_MAX_FB_NUM)
		return STATUS_DEVICE_PROTOCOL_ERROR;
	if (!crop.left && !crop.top && !crop.width && !crop.height) {
		crop.width = p.pic_w;
		crop.height = p.pic_h;
	}
	if (crop.left < 0 || crop.top < 0 || (ULONG)crop.left >= p.pic_w || (ULONG)crop.top >= p.pic_h ||
	    !crop.width || !crop.height || crop.width > p.pic_w - (ULONG)crop.left ||
	    crop.height > p.pic_h - (ULONG)crop.top || crop.width > slot->Width || crop.height > slot->Height)
		return STATUS_DEVICE_PROTOCOL_ERROR;

	l->Width = p.pic_w;
	l->Height = p.pic_h;
	l->BufferWidth = p.buf_w;
	l->BufferHeight = p.buf_h;
	l->PlaneBytes[0] = p.fb_sz[0];
	l->PlaneBytes[1] = p.fb_sz[1];
	l->CropLeft = (ULONG)crop.left;
	l->CropTop = (ULONG)crop.top;
	l->CropWidth = crop.width;
	l->CropHeight = crop.height;
	l->Fourcc = p.fourcc;
	l->BitDepth = p.bitdepth;
	l->LayoutMode = p.layout_mode;
	l->Dpb = dpb;
	return STATUS_SUCCESS;
}

static NTSTATUS VdecIpiError(DEVICE_CONTEXT *c, VCU_SESSION *slot, int r)
{
	if (r != VDEC_E_DECODE)
		DecoderBlock(c);
	slot->NeedsFlush = TRUE;
	return r == VCU_E_TIMEDOUT ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS VdecCollect(VCU_SESSION *slot)
{
	if (vdec_queue_collect(&slot->Instance, &slot->Queue)) {
		slot->NeedsFlush = TRUE;
		return STATUS_DEVICE_PROTOCOL_ERROR;
	}
	return STATUS_SUCCESS;
}

static void VdecStatus(const VCU_SESSION *slot, MTK_VDEC_STATUS_OUT *out)
{
	const struct vdec_fb_entry *entry = vdec_queue_peek(&slot->Queue);

	RtlZeroMemory(out, sizeof(*out));
	out->Held = slot->Queue.held;
	out->NextFrame = entry ? (ULONG)entry->vdec_fb_va - 1 : MTK_VDEC_NO_FRAME;
	out->Changed = slot->Changed;
	out->ReplayInput = slot->ReplayBytes != 0;
	out->Layout = slot->Layout;
	if (entry) {
		ULONG frame = (ULONG)entry->vdec_fb_va - 1;
		if (frame < DEC_MAX_FB_NUM)
			out->NextLayout = slot->Frames[frame].Layout;
	}
}

static BOOLEAN VdecUserRange(ULONGLONG addr, ULONG bytes)
{
	return addr && bytes && addr <= (ULONG_PTR)MmHighestUserAddress &&
	       bytes - 1 <= (ULONG_PTR)MmHighestUserAddress - addr;
}

static NTSTATUS VdecSubmit(DEVICE_CONTEXT *c, VCU_SESSION *slot, const MTK_VDEC_SUBMIT_IN *o,
			   MTK_VDEC_STATUS_OUT *out)
{
	struct vdec_bs bs = {0};
	struct vdec_frame frame = {0}, *target = NULL;
	VCU_BUFFER *stream, *image = NULL;
	ULONG bytes, chromaOffset;
	BOOLEAN replay = slot->ReplayBytes != 0, haveLayout = slot->Layout.Width != 0;
	NTSTATUS s;
	int r;

	if ((o->Frame != MTK_VDEC_NO_FRAME && o->Frame >= DEC_MAX_FB_NUM) || o->Reserved[0] || o->Reserved[1])
		return STATUS_INVALID_PARAMETER;
	/* The stock validation library needs the boot data at first START.
	 * The service can still start and answer capability queries. */
	if (c->DevinfoLen <= sizeof(uint32_t) || !VdecRegResourcesReady(c))
		return STATUS_DEVICE_NOT_READY;
	if (slot->NeedsDrain || slot->NeedsFlush)
		return STATUS_INVALID_DEVICE_STATE;
	if (replay) {
		if (o->Data || o->Bytes || o->Frame == MTK_VDEC_NO_FRAME)
			return STATUS_INVALID_PARAMETER;
		bs.index = slot->ReplayIndex;
		bs.bytes = slot->ReplayBytes;
	} else {
		if (o->Bytes > VDEC_MAX_BS_BYTES || !VdecUserRange(o->Data, o->Bytes))
			return STATUS_INVALID_PARAMETER;
		for (; bs.index < DEC_MAX_BS_NUM; ++bs.index)
			if (!(slot->Queue.bitstreams & (1ull << bs.index)))
				break;
		if (bs.index == DEC_MAX_BS_NUM)
			return STATUS_DEVICE_BUSY;
		bs.bytes = o->Bytes;
	}
	if (o->Frame != MTK_VDEC_NO_FRAME) {
		const ULONG i = o->Frame;

		if (!slot->Layout.Width)
			return STATUS_INVALID_DEVICE_STATE;
		if ((slot->Queue.held & (1ull << i)) || slot->Queue.ready[i])
			return STATUS_DEVICE_BUSY;
		chromaOffset = (ULONG)ROUND_TO_PAGES(slot->Layout.PlaneBytes[0]);
		bytes = (chromaOffset + slot->Layout.PlaneBytes[1] + VDEC_BS_ALIGN - 1) & ~(VDEC_BS_ALIGN - 1);
		s = VdecBuffer(c, slot->File, &slot->Frames[i].Buffer, bytes, &image);
		if (!NT_SUCCESS(s))
			return s;
		frame.index = i;
		frame.dma[0] = image->Iova;
		frame.dma[1] = image->Iova + chromaOffset;
		target = &frame;
	}

	bs.capacity = (bs.bytes + VDEC_BS_ALIGN - 1) & ~(VDEC_BS_ALIGN - 1);
	s = VdecBuffer(c, slot->File, &slot->Bitstreams[bs.index], bs.capacity, &stream);
	if (!NT_SUCCESS(s))
		return s;
	if (!replay) {
		__try {
			ProbeForRead((PVOID)(ULONG_PTR)o->Data, bs.bytes, 1);
			RtlCopyMemory(stream->SystemVa, (PVOID)(ULONG_PTR)o->Data, bs.bytes);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return GetExceptionCode();
		}
		RtlZeroMemory((PUCHAR)stream->SystemVa + bs.bytes, bs.capacity - bs.bytes);
	}
	KeFlushIoBuffers(stream->Pages, FALSE, TRUE);
	bs.dma = stream->Iova;

	if (target) {
		RtlZeroMemory(image->SystemVa, image->Bytes);
		KeFlushIoBuffers(image->Pages, TRUE, TRUE);
		slot->Frames[frame.index].Layout = slot->Layout;
		slot->Queue.held |= 1ull << frame.index;
	}
	slot->Queue.bitstreams |= 1ull << bs.index;
	r = vdec_inst_decode(&slot->Instance, &bs, target, &slot->Changed, VDEC_COMMAND_MS);
	if (r)
		return VdecIpiError(c, slot, r);
	s = VdecCollect(slot);
	if (!NT_SUCCESS(s))
		return s;
	slot->ReplayBytes = 0;
	if (slot->Changed & (VDEC_HW_NOT_SUPPORT | VDEC_NEED_SEQ_HEADER)) {
		RtlZeroMemory(&slot->Layout, sizeof(slot->Layout));
		slot->NeedsFlush = slot->Queue.held || slot->Queue.bitstreams;
	} else {
		if (slot->Changed & (VDEC_RES_CHANGE | VDEC_CROP_CHANGED)) {
			s = VdecLayout(slot);
			if (!NT_SUCCESS(s)) {
				slot->NeedsFlush = TRUE;
				return s;
			}
			slot->NeedsDrain = haveLayout && (slot->Changed & VDEC_RES_CHANGE);
		}
		if (slot->Changed & (VDEC_RES_CHANGE | VDEC_NEED_MORE_OUTPUT_BUF)) {
			slot->ReplayIndex = bs.index;
			slot->ReplayBytes = bs.bytes;
		}
	}
	VdecStatus(slot, out);
	return STATUS_SUCCESS;
}

static NTSTATUS VdecCopy(DEVICE_CONTEXT *c, VCU_SESSION *slot, const MTK_VDEC_COPY_IN *o, MTK_VDEC_COPY_OUT *out)
{
	const struct vdec_fb_entry *entry = vdec_queue_peek(&slot->Queue);
	const VCU_FRAME *f;
	VCU_BUFFER *b;
	ULONG y, uv;
	PVOID p0, p1;
	BOOLEAN inUse;

	if (o->Reserved || o->Frame >= DEC_MAX_FB_NUM)
		return STATUS_INVALID_PARAMETER;
	if (slot->NeedsFlush)
		return STATUS_INVALID_DEVICE_STATE;
	if (!entry || (ULONG)entry->vdec_fb_va - 1 != o->Frame)
		return STATUS_NO_MORE_ENTRIES;
	f = &slot->Frames[o->Frame];
	y = f->Layout.PlaneBytes[0];
	uv = f->Layout.PlaneBytes[1];
	if (o->Capacity[0] < y || o->Capacity[1] < uv)
		return STATUS_BUFFER_TOO_SMALL;
	if (!VdecUserRange(o->Plane[0], y) || !VdecUserRange(o->Plane[1], uv) ||
	    (o->Plane[0] < o->Plane[1] + uv && o->Plane[1] < o->Plane[0] + y))
		return STATUS_INVALID_PARAMETER;
	b = &c->Buffers[f->Buffer - 1];
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	inUse = b->GceUses != 0;
	KeReleaseMutex(&c->BufferLock, FALSE);
	if (inUse)
		return STATUS_DEVICE_BUSY;

	p0 = (PVOID)(ULONG_PTR)o->Plane[0];
	p1 = (PVOID)(ULONG_PTR)o->Plane[1];
	KeFlushIoBuffers(b->Pages, TRUE, TRUE);
	__try {
		ProbeForRead(p0, y, 1);
		ProbeForRead(p1, uv, 1);
		RtlCopyMemory(p0, b->SystemVa, y);
		RtlCopyMemory(p1, (PUCHAR)b->SystemVa + ROUND_TO_PAGES(y), uv);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return GetExceptionCode();
	}
	RtlZeroMemory(out, sizeof(*out));
	out->Timestamp = entry->timestamp;
	out->Layout = f->Layout;
	out->Flags = entry->flags;
	out->Field = entry->field;
	vdec_queue_pop(&slot->Queue);
	return STATUS_SUCCESS;
}

static NTSTATUS VdecReset(DEVICE_CONTEXT *c, VCU_SESSION *slot, const MTK_VDEC_RESET_IN *o, MTK_VDEC_STATUS_OUT *out)
{
	BOOLEAN flush = o->Mode == MTK_VDEC_FLUSH;
	NTSTATUS s;
	int r;

	if (o->Mode > MTK_VDEC_DRAIN || o->Reserved)
		return STATUS_INVALID_PARAMETER;
	if (slot->NeedsFlush && !flush)
		return STATUS_INVALID_DEVICE_STATE;
	r = vdec_inst_reset(&slot->Instance, flush ? VDEC_FLUSH : VDEC_DRAIN, VDEC_COMMAND_MS);
	if (r)
		return VdecIpiError(c, slot, r);
	if (flush) {
		RtlZeroMemory(slot->Queue.ready, sizeof(slot->Queue.ready));
		slot->Queue.head = slot->Queue.count = 0;
	}
	s = VdecCollect(slot);
	if (!NT_SUCCESS(s))
		return s;
	if (flush) {
		if (slot->Queue.held || slot->Queue.bitstreams) {
			slot->NeedsFlush = TRUE;
			return STATUS_DEVICE_PROTOCOL_ERROR;
		}
		RtlZeroMemory(&slot->Queue, sizeof(slot->Queue));
		if (slot->NeedsFlush)
			RtlZeroMemory(&slot->Layout, sizeof(slot->Layout));
		slot->NeedsFlush = FALSE;
		slot->ReplayBytes = 0;
	}
	slot->NeedsDrain = FALSE;
	slot->Changed = 0;
	VdecStatus(slot, out);
	return STATUS_SUCCESS;
}

static NTSTATUS OpenEncoder(DEVICE_CONTEXT *c, WDFFILEOBJECT file, const MTK_VENC_OPEN_IN *o)
{
	VCU_ENCODER_SESSION *slot = NULL;
	NTSTATUS s = STATUS_DEVICE_NOT_READY;
	BOOLEAN ready;
	int r;

	if ((o->Codec != VENC_H264 && o->Codec != VENC_H265) || o->Reserved)
		return STATUS_INVALID_PARAMETER;
	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		return STATUS_INVALID_DEVICE_STATE;
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	if (!file || !CanOpenCodec(c))
		goto out;
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	ready = c->CodecReady && c->CodecGates[CODEC_VENC] && c->Regs[MMU_BLK_LARB7] &&
		c->Power.Header.Version >= MTK_VCODEC_POWER_CLOCK_VERSION;
	KeReleaseMutex(&c->CodecLock, FALSE);
	if (!ready)
		goto out;
	for (ULONG i = 0; i < RTL_NUMBER_OF(c->Encoders); ++i) {
		if (c->Encoders[i].File == file) {
			s = STATUS_DEVICE_BUSY;
			goto out;
		}
		if (!c->Encoders[i].File && !slot)
			slot = &c->Encoders[i];
	}
	if (!slot) {
		s = STATUS_INSUFFICIENT_RESOURCES;
		goto out;
	}
	r = venc_inst_open(&c->Encoder, &slot->Instance, o->Codec, 3000);
	if (r) {
		if (slot->Instance.id)
			(void)CodecTransition(c, CodecDrop, CODEC_VENC, slot->Instance.id, 0);
		s = r == VCU_E_TIMEDOUT ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR;
		goto out;
	}
	slot->File = file;
	s = STATUS_SUCCESS;
out:
	KeReleaseMutex(&c->SessionLock, FALSE);
	return s;
}

static void CloseSessions(DEVICE_CONTEXT *c, WDFFILEOBJECT file)
{
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	for (ULONG i = 0; i < RTL_NUMBER_OF(c->Sessions); ++i) {
		VCU_SESSION *slot = &c->Sessions[i];

		if (slot->File && (!file || slot->File == file)) {
			const int idle = !slot->Queue.held && !slot->Queue.bitstreams && !slot->NeedsFlush;
			int r = VCU_E_PERM, power;

			if (c->DecoderBlocked || c->Core.run_seen != 1 || c->SurpriseRemoved) {
				vdec_inst_forget(&slot->Instance);
			} else {
				r = vdec_inst_close(&slot->Instance, VDEC_COMMAND_MS);
				if (r && r != VDEC_E_DECODE)
					DecoderBlock(c);
			}
			power = CodecTransition(c, CodecDrop, CODEC_VDEC, slot->Instance.id, 0);
			RetireVdecBuffers(c, slot->File, !idle && (r || power));
			ObDereferenceObject(slot->Process);
			slot->File = NULL;
		}
	}
	for (ULONG i = 0; i < RTL_NUMBER_OF(c->Encoders); ++i) {
		VCU_ENCODER_SESSION *slot = &c->Encoders[i];

		if (slot->File && (!file || slot->File == file)) {
			(void)venc_inst_close(&slot->Instance, 1000);
			(void)CodecTransition(c, CodecDrop, CODEC_VENC, slot->Instance.id, 0);
			slot->File = NULL;
		}
	}
	KeReleaseMutex(&c->SessionLock, FALSE);
}

typedef union {
	MTK_VDEC_OPEN_IN Open;
	MTK_VDEC_SUBMIT_IN Submit;
	MTK_VDEC_COPY_IN Copy;
	MTK_VDEC_RESET_IN Reset;
} VCU_DECODE_INPUT;

static NTSTATUS VdecSessionCall(DEVICE_CONTEXT *c, WDFFILEOBJECT file, ULONG code,
				const VCU_DECODE_INPUT *in, PVOID out)
{
	NTSTATUS s = STATUS_DEVICE_NOT_READY;

	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	if (c->DecoderBlocked || !CanOpenCodec(c))
		goto done;
	for (ULONG i = 0; file && i < RTL_NUMBER_OF(c->Sessions); ++i) {
		VCU_SESSION *slot = &c->Sessions[i];

		if (slot->File != file)
			continue;
		if (slot->Process != PsGetCurrentProcess()) {
			s = STATUS_ACCESS_DENIED;
			break;
		}
		switch (code) {
		case IOCTL_MTK_VDEC_SUBMIT:
			s = VdecSubmit(c, slot, &in->Submit, out);
			break;
		case IOCTL_MTK_VDEC_STATUS:
			VdecStatus(slot, out);
			s = STATUS_SUCCESS;
			break;
		case IOCTL_MTK_VDEC_COPY:
			s = VdecCopy(c, slot, &in->Copy, out);
			break;
		case IOCTL_MTK_VDEC_RESET:
			s = VdecReset(c, slot, &in->Reset, out);
			break;
		}
		break;
	}
done:
	KeReleaseMutex(&c->SessionLock, FALSE);
	return s;
}

/* A decode session's call (mtk_vdec_kmd.h), from maliwddm in kernel mode.
 * Keep the synchronous caller context for the limited CPU copies. */
static void VdecQuery(DEVICE_CONTEXT *c, MTK_VDEC_QUERY_OUT *out)
{
	uint32_t word, width, height;
	BOOLEAN ready;

	RtlZeroMemory(out, sizeof(*out));
	out->Version = MTK_VDEC_ABI_VERSION;
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	ready = vcu_devinfo_codec(c->Devinfo, c->DevinfoLen, &word) && !c->DecoderBlocked && CanOpenCodec(c) &&
		c->CodecReady &&
		VdecRegResourcesReady(c) &&
		c->CodecGates[CODEC_VDEC] && c->Regs[CodecLarb(CODEC_VDEC)] &&
		c->PowerQueried && c->PowerToken && c->ParentHeld &&
		c->Power.Header.Version >= MTK_VCODEC_POWER_CLOCK_VERSION &&
		VcuIrqAvailable(&c->CodecIrq[CODEC_VDEC]);
	if (ready) {
		out->Codecs = MTK_VDEC_CAP_H264 | (word & VCU_DEVINFO_NO_HEVC ? 0 : MTK_VDEC_CAP_HEVC) |
			      (word & VCU_DEVINFO_NO_VP9 ? 0 : MTK_VDEC_CAP_VP9);
		vcu_devinfo_picture(word, &width, &height);
		for (ULONG i = 0; i < RTL_NUMBER_OF(out->MaxWidth); i++) {
			if (out->Codecs & (1u << i)) {
				out->MaxWidth[i] = width;
				out->MaxHeight[i] = height;
			}
		}
	}
	KeReleaseMutex(&c->CodecLock, FALSE);
	KeReleaseMutex(&c->SessionLock, FALSE);
}

static void VdecCall(DEVICE_CONTEXT *c, WDFREQUEST request, ULONG code, size_t inLen, size_t outLen)
{
	NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
	PVOID buffer, out = NULL;
	VCU_DECODE_INPUT in;
	unsigned inSize, outSize = 0;
	WDFFILEOBJECT file = WdfRequestGetFileObject(request);

	if (WdfRequestGetRequestorMode(request) != KernelMode) {
		s = STATUS_ACCESS_DENIED;
		goto done;
	}
	if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
		s = STATUS_INVALID_DEVICE_STATE;
		goto done;
	}
	if (!mtk_vdec_kmd_sizes(code, &inSize, &outSize))
		goto done;
	if (inLen != inSize || outLen != outSize) {
		s = STATUS_INVALID_PARAMETER;
		goto done;
	}
	if (inSize) {
		s = WdfRequestRetrieveInputBuffer(request, inSize, &buffer, NULL);
		if (!NT_SUCCESS(s))
			goto done;
		RtlCopyMemory(&in, buffer, inSize);
	}
	if (outSize) {
		s = WdfRequestRetrieveOutputBuffer(request, outSize, &out, NULL);
		if (!NT_SUCCESS(s))
			goto done;
	}
	if (code == IOCTL_MTK_VDEC_QUERY) {
		VdecQuery(c, out);
		s = STATUS_SUCCESS;
	} else if (code == IOCTL_MTK_VDEC_OPEN) {
		const MTK_VDEC_OPEN_IN *o = &in.Open;
		LONG n = InterlockedIncrement(&c->VdecOpens);

		s = OpenDecoder(c, file, o);
		if (n <= 8 || n % 64 == 0)
			RecWrite(c, VCU_DECODE, s, VDEC_EV_OPEN, o->Codec, (o->Width & 0xFFFF) | o->Height << 16,
				 (ULONG)n);
	} else {
		s = VdecSessionCall(c, file, code, &in, out);
	}
done:
	WdfRequestCompleteWithInformation(request, s, NT_SUCCESS(s) ? outSize : 0);
}

static void VencCall(DEVICE_CONTEXT *c, WDFREQUEST request, ULONG code)
{
	NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
	PVOID in;

	if (WdfRequestGetRequestorMode(request) != KernelMode)
		s = STATUS_ACCESS_DENIED;
	else if (code == IOCTL_MTK_VENC_OPEN) {
		s = WdfRequestRetrieveInputBuffer(request, sizeof(MTK_VENC_OPEN_IN), &in, NULL);
		if (NT_SUCCESS(s))
			s = OpenEncoder(c, WdfRequestGetFileObject(request), in);
	}
	WdfRequestComplete(request, s);
}

static VOID EvtIoInCallerContext(WDFDEVICE device, WDFREQUEST request)
{
	DEVICE_CONTEXT *c = Ctx(device);
	WDF_REQUEST_PARAMETERS p;
	NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
	size_t info = 0;
	PVOID in = NULL, out = NULL;

	WDF_REQUEST_PARAMETERS_INIT(&p);
	WdfRequestGetParameters(request, &p);
	if (p.Type != WdfRequestTypeDeviceControl) {
		s = WdfDeviceEnqueueRequest(device, request);
		if (!NT_SUCCESS(s))
			WdfRequestComplete(request, s);
		return;
	}
	if (HasFileRef(WdfRequestGetFileObject(request), &VdecRef)) {
		VdecCall(c, request, p.Parameters.DeviceIoControl.IoControlCode,
			 p.Parameters.DeviceIoControl.InputBufferLength, p.Parameters.DeviceIoControl.OutputBufferLength);
		return;
	}
	if (HasFileRef(WdfRequestGetFileObject(request), &VencRef)) {
		VencCall(c, request, p.Parameters.DeviceIoControl.IoControlCode);
		return;
	}
	if (WdfRequestGetFileObject(request) != c->Service) {
		WdfRequestComplete(request, STATUS_ACCESS_DENIED);
		return;
	}
	switch (p.Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_MTKVCU_CALL:
		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_call), &in, NULL);
		if (NT_SUCCESS(s))
			s = WdfRequestRetrieveOutputBuffer(request, sizeof(struct mtkvcu_call), &out, NULL);
		if (NT_SUCCESS(s)) {
			/* METHOD_BUFFERED: in and out are the same system buffer. */
			struct mtkvcu_call *call = out;

			call->result = VcuCall(c, WdfRequestGetFileObject(request), call);
			info = sizeof(*call);
		}
		break;
	case IOCTL_MTKVCU_GCE_SUBMIT: {
		size_t length;

		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_gce_submit), &in, &length);
		if (NT_SUCCESS(s))
			s = WdfRequestRetrieveOutputBuffer(request, sizeof(struct mtkvcu_gce_reply), &out, NULL);
		if (NT_SUCCESS(s)) {
			int32_t result = GceSubmit(c, WdfRequestGetFileObject(request), in, length);

			((struct mtkvcu_gce_reply *)out)->result = result;
			info = sizeof(struct mtkvcu_gce_reply);
		}
		break;
	}
	case IOCTL_MTKVCU_SHMEM:
		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_shmem), &in, NULL);
		if (NT_SUCCESS(s)) {
			KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
			s = TakeShmem(c, WdfRequestGetFileObject(request), in);
			KeReleaseMutex(&c->BufferLock, FALSE);
		}
		break;
	case IOCTL_MTKVCU_VDEC_REG32:
		if (p.Parameters.DeviceIoControl.InputBufferLength != sizeof(struct mtkvcu_vdec_reg32) ||
		    p.Parameters.DeviceIoControl.OutputBufferLength != sizeof(struct mtkvcu_vdec_reg32)) {
			s = STATUS_INVALID_PARAMETER;
			break;
		}
		s = WdfRequestRetrieveOutputBuffer(request, sizeof(struct mtkvcu_vdec_reg32), &out, NULL);
		if (NT_SUCCESS(s)) {
			/* The buffered request shares its input and output. */
			s = VdecReg32(c, request, out);
			if (NT_SUCCESS(s))
				info = sizeof(struct mtkvcu_vdec_reg32);
		}
		break;
	case IOCTL_MTKVCU_MAP:
		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_map), &in, NULL);
		if (NT_SUCCESS(s))
			s = WdfRequestRetrieveOutputBuffer(request, sizeof(struct mtkvcu_map), &out, NULL);
		if (NT_SUCCESS(s)) {
			struct mtkvcu_map *m = out;
			LONG n = InterlockedIncrement(&c->Maps);

			s = MapBuffer(c, request, m);
			if (n <= 8 || n % 64 == 0)
				RecWrite(c, VCU_MAP, s, (ULONG)m->offset, (ULONG)m->len, (ULONG)n, 0);
			if (NT_SUCCESS(s))
				info = sizeof(*m);
		}
		break;
	case IOCTL_MTKVCU_DEVINFO:
		s = STATUS_SUCCESS;
		if (c->DevinfoLen) {
			size_t outLen = 0;
			int32_t n;

			s = WdfRequestRetrieveOutputBuffer(request, 1, &out, &outLen);
			if (NT_SUCCESS(s)) {
				n = vcu_devinfo_answer(c->Devinfo, c->DevinfoLen, out, outLen);
				if (n < 0)
					s = STATUS_BUFFER_TOO_SMALL;
				else
					info = (size_t)n;
			}
		}
		break;
	}
	WdfRequestCompleteWithInformation(request, s, info);
}

static VOID EvtIoDeviceControl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
	UNREFERENCED_PARAMETER(queue);
	UNREFERENCED_PARAMETER(outLen);
	UNREFERENCED_PARAMETER(inLen);
	UNREFERENCED_PARAMETER(code);
	WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
}

static VOID EvtFileCreate(WDFDEVICE device, WDFREQUEST request, WDFFILEOBJECT file)
{
	DEVICE_CONTEXT *c = Ctx(device);
	PUNICODE_STRING name = WdfFileObjectGetFileName(file);
	NTSTATUS s = STATUS_SUCCESS;

	/* IOMMU lease queries and codec sessions have kernel-only references. */
	if (name && (RtlEqualUnicodeString(name, &IommuRef, TRUE) || RtlEqualUnicodeString(name, &VdecRef, TRUE) ||
		     RtlEqualUnicodeString(name, &VencRef, TRUE))) {
		WdfRequestComplete(request, WdfRequestGetRequestorMode(request) == KernelMode ? STATUS_SUCCESS
											 : STATUS_ACCESS_DENIED);
		return;
	}
	/* Reject a replacement service until the previous buffers are unmapped. */
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	if (c->BuffersPending)
		s = STATUS_DEVICE_NOT_READY;
	else if (InterlockedCompareExchangePointer((PVOID volatile *)&c->Service, file, NULL) != NULL)
		s = STATUS_SHARING_VIOLATION;
	else {
		c->ServiceProcess = PsGetCurrentProcess();
		ObReferenceObject(c->ServiceProcess);
		c->DecoderBlocked = FALSE;
		InterlockedExchange(&c->RegRefused, 0);
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
	KeReleaseMutex(&c->SessionLock, FALSE);
	if (s == STATUS_SUCCESS)
		RecWrite(c, VCU_SERVICE, s, HandleToULong(PsGetCurrentProcessId()), 1, 0, 0);
	WdfRequestComplete(request, s);
}

static VOID EvtFileCleanup(WDFFILEOBJECT file)
{
	DEVICE_CONTEXT *c = Ctx(WdfFileObjectGetDevice(file));
	PEPROCESS serviceProcess;
	int r;

	if (c->Service != file) {
		if (HasFileRef(file, &VdecRef) || HasFileRef(file, &VencRef))
			CloseSessions(c, file);
		return;
	}
	vcu_core_daemon_gone(&c->Core);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	GceCancel(c, TRUE, FALSE);
	CloseCodecIrqs(c);
	KeReleaseMutex(&c->CodecLock, FALSE);
	CloseSessions(c, NULL);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	DropShmem(c);
	for (ULONG i = MTKVCU_SERVICE_BUFFERS; i < VCU_BUFFERS; ++i)
		UnmapView(c, &c->Buffers[i]);
	r = DropBuffers(c);
	RecWrite(c, VCU_SERVICE, r ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS, HandleToULong(PsGetCurrentProcessId()),
		 0, c->Core.sends, c->Core.timeouts);
	serviceProcess = c->ServiceProcess;
	c->ServiceProcess = NULL;
	InterlockedExchangePointer((PVOID volatile *)&c->Service, NULL);
	KeReleaseMutex(&c->BufferLock, FALSE);
	ObDereferenceObject(serviceProcess);
}

/* VCU0's DVIN, LK's devinfo as the firmware republishes it, kept for the
 * service. PASSIVE_LEVEL, each start. No DVIN, an empty buffer, a failed
 * evaluation and bytes that are not LK's devinfo all leave the service no
 * file, which the stock files handle as on a device without the
 * property; the start goes on either way. */
C_ASSERT(VCU_ACPI_OUT_SIGNATURE == ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE);
C_ASSERT(VCU_ACPI_OUT_ARG_TYPE == FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument));
/* MSVC takes no subscript in a constant offset: Argument[0] is Argument. */
C_ASSERT(VCU_ACPI_OUT_ARG_DATA ==
	 FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data));
C_ASSERT(VCU_ACPI_ARG_BUFFER == ACPI_METHOD_ARGUMENT_BUFFER);
C_ASSERT(VCU_DEVINFO_MAX_BYTES == MTKVCU_DEVINFO_MAX);

static void DevinfoRead(DEVICE_CONTEXT *c)
{
	const ULONG outSize = VCU_ACPI_OUT_ARG_DATA + VCU_DEVINFO_MAX_BYTES;
	ACPI_EVAL_INPUT_BUFFER in;
	WDF_MEMORY_DESCRIPTOR inDesc, outDesc;
	ULONG_PTR got = 0;
	PUCHAR out;
	uint32_t len = 0, word;
	ULONG kind = VCU_DEVINFO_BAD;
	NTSTATUS s;

	c->DevinfoLen = 0;
	out = ExAllocatePool2(POOL_FLAG_PAGED, outSize, TAG);
	if (!out) {
		s = STATUS_INSUFFICIENT_RESOURCES;
	} else {
		RtlZeroMemory(&in, sizeof(in));
		in.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
		in.MethodNameAsUlong = (ULONG)'NIVD'; /* "DVIN" */
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &in, sizeof(in));
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, out, outSize);
		s = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(c->Device), NULL, IOCTL_ACPI_EVAL_METHOD,
						      &inDesc, &outDesc, NULL, &got);
		if (s == STATUS_OBJECT_NAME_NOT_FOUND) {
			kind = VCU_DEVINFO_NONE;
		} else if (NT_SUCCESS(s)) {
			kind = vcu_devinfo_take(out, (uint32_t)got, c->Devinfo, &len);
			c->DevinfoLen = len;
			if (kind == VCU_DEVINFO_BAD)
				s = STATUS_INVALID_PARAMETER;
		}
		ExFreePoolWithTag(out, TAG);
	}
	(void)vcu_devinfo_codec(c->Devinfo, c->DevinfoLen, &word);
	RecWrite(c, VCU_DEVINFO, s, kind, c->DevinfoLen,
		 c->DevinfoLen ? vcu_devinfo_le32(c->Devinfo) : 0, word);
}

static PUCHAR MapVcuPage(ULONG range, ULONG offset, const CM_PARTIAL_RESOURCE_DESCRIPTOR *raw,
			 const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated)
{
	const USHORT access = CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY;
	PHYSICAL_ADDRESS pa;

	if (!raw || raw->Type != CmResourceTypeMemory ||
	    (raw->Flags & access) || (translated->Flags & access) ||
	    (ULONGLONG)raw->u.Memory.Start.QuadPart != known_ranges[range].pa ||
	    raw->u.Memory.Length != known_ranges[range].len ||
	    translated->u.Memory.Length != raw->u.Memory.Length ||
	    offset + VCU_REGISTER_BYTES > raw->u.Memory.Length)
		return NULL;
	pa.QuadPart = translated->u.Memory.Start.QuadPart + offset;
	return MmMapIoSpaceEx(pa, VCU_REGISTER_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
}

/* The SMI common's settings as the firmware left them, read only: the
 * stock kernel writes 0xb, 0x4514, 0xe100e10 and 0x4f1 to these
 * (mtk-smi.c:5251). With DISP held: its clocks are larb0's. */
static void SmiRecord(DEVICE_CONTEXT *c, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	for (ULONG i = 0; i < WdfCmResourceListGetCount(raw) && i < WdfCmResourceListGetCount(translated); i++) {
		PUCHAR smi = MapVcuPage(R_SMI, 0, WdfCmResourceListGetDescriptor(raw, i),
					WdfCmResourceListGetDescriptor(translated, i));

		if (!smi)
			continue;
		RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_SMI,
			 (READ_REGISTER_ULONG((volatile ULONG *)(smi + 0x100)) & 0xffff) |
				 READ_REGISTER_ULONG((volatile ULONG *)(smi + 0x300)) << 16,
			 READ_REGISTER_ULONG((volatile ULONG *)(smi + 0x220)),
			 READ_REGISTER_ULONG((volatile ULONG *)(smi + 0x234)));
		MmUnmapIoSpace(smi, VCU_REGISTER_BYTES);
		return;
	}
}

static void MapCodecInterruptPages(DEVICE_CONTEXT *c, ULONG range, const CM_PARTIAL_RESOURCE_DESCRIPTOR *raw,
				   const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated)
{
	PUCHAR *decode = c->CodecIrq[CODEC_VDEC].Regs;
	PUCHAR *encode = c->CodecIrq[CODEC_VENC].Regs;

	if (range == R_VDEC) {
		if (!decode[CODEC_IRQ_DEC_BASE])
			decode[CODEC_IRQ_DEC_BASE] = MapVcuPage(range, 0, raw, translated);
		if (!decode[CODEC_IRQ_DEC_MISC])
			decode[CODEC_IRQ_DEC_MISC] = MapVcuPage(range, VDEC_MISC_OFFSET, raw, translated);
	} else if (range == R_VENC_SYS && !encode[CODEC_IRQ_ENC_CORE]) {
		encode[CODEC_IRQ_ENC_CORE] = MapVcuPage(range, 0, raw, translated);
	}
}

static BOOLEAN VdecRegAlias(ULONG i)
{
	return i == VCU_VDEC_MMIO_PAGE_BASE || i == VCU_VDEC_MMIO_PAGE_MISC0 || i == VCU_VDEC_MMIO_PAGE_SYS;
}

static void MapVdecCpuPages(DEVICE_CONTEXT *c, const CM_PARTIAL_RESOURCE_DESCRIPTOR *raw,
			    const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated)
{
	/* Reuse pages already mapped by the IRQ and island drivers. */
	c->VdecCpuRegs[VCU_VDEC_MMIO_PAGE_BASE] = c->CodecIrq[CODEC_VDEC].Regs[CODEC_IRQ_DEC_BASE];
	c->VdecCpuRegs[VCU_VDEC_MMIO_PAGE_MISC0] = c->CodecIrq[CODEC_VDEC].Regs[CODEC_IRQ_DEC_MISC];
	c->VdecCpuRegs[VCU_VDEC_MMIO_PAGE_SYS] = c->CodecGates[CODEC_VDEC];
	for (ULONG i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; ++i)
		if (!VdecRegAlias(i) && !c->VdecCpuRegs[i])
			c->VdecCpuRegs[i] = MapVcuPage(R_VDEC, vcu_vdec_mmio_pages[i] * VCU_REGISTER_BYTES, raw, translated);
}

static void RememberCodecInterrupt(DEVICE_CONTEXT *c, const CM_PARTIAL_RESOURCE_DESCRIPTOR *raw,
				   const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated)
{
	enum codec_engine engine;

	if (!raw || raw->Type != CmResourceTypeInterrupt)
		return;
	if (raw->u.Interrupt.Vector == VDEC_GSIV)
		engine = CODEC_VDEC;
	else if (raw->u.Interrupt.Vector == VENC_GSIV)
		engine = CODEC_VENC;
	else
		return;
	if ((raw->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE)) ||
	    raw->ShareDisposition == CmResourceShareShared)
		translated = NULL;
	VcuIrqResource(&c->CodecIrq[engine], translated);
}

static NTSTATUS EvtPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);
	ULONG i, k, unknown = 0;
	NTSTATUS s;

	if (c->RetainDma)
		return STATUS_DEVICE_HARDWARE_ERROR;
	c->D0StopStatus = STATUS_SUCCESS;
	for (i = 0; i < CODEC_ENGINES; i++)
		c->CodecIrq[i].Seen = c->CodecIrq[i].Assigned = FALSE;
	RecOpen(c);
	c->Found = c->Ranges = c->Interrupts = 0;
	for (i = 0; i < WdfCmResourceListGetCount(translated); i++) {
		PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);

		if (d->Type == CmResourceTypeInterrupt) {
			c->Interrupts++;
			if (i < WdfCmResourceListGetCount(raw))
				RememberCodecInterrupt(c, WdfCmResourceListGetDescriptor(raw, i), d);
			continue;
		}
		if (d->Type != CmResourceTypeMemory)
			continue;
		c->Ranges++;
		for (k = 0; k < NRANGES; k++)
			if ((ULONGLONG)d->u.Memory.Start.QuadPart == known_ranges[k].pa &&
			    d->u.Memory.Length >= known_ranges[k].len)
				break;
		if (k < NRANGES)
			c->Found |= 1u << k;
		else
			unknown++;
		if (i < WdfCmResourceListGetCount(raw)) {
			PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);

			MapCodecInterruptPages(c, k, r, d);
			if (k == R_VDEC) {
				if (!c->CodecGates[CODEC_VDEC])
					c->CodecGates[CODEC_VDEC] = MapVcuPage(k, VDEC_GATE_OFFSET, r, d);
				if (!c->Regs[MMU_BLK_LARB4])
					c->Regs[MMU_BLK_LARB4] = MapVcuPage(k, VDEC_LARB_OFFSET, r, d);
				MapVdecCpuPages(c, r, d);
			} else if (k == R_LARB7 && !c->Regs[MMU_BLK_LARB7]) {
				c->Regs[MMU_BLK_LARB7] = MapVcuPage(k, 0, r, d);
			} else if (k == R_VENC_GATE && !c->CodecGates[CODEC_VENC]) {
				c->CodecGates[CODEC_VENC] = MapVcuPage(k, 0, r, d);
			} else if (k == R_GCE && !c->Gce.Registers) {
				c->Gce.Registers = MapVcuPage(k, 0, r, d);
			}
		}
		if (k == R_IOMMU || k == R_LARB0 || k == R_LARB1) {
			unsigned blk = k == R_IOMMU ? MMU_BLK_IOMMU : k == R_LARB0 ? MMU_BLK_LARB0 : MMU_BLK_LARB1;

			/* Bank 0's page of the IOMMU; the secure banks are not ours. */
			if (!c->Regs[blk])
				c->Regs[blk] = MmMapIoSpaceEx(d->u.Memory.Start, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
		}
	}
	s = (c->Found & R_REQUIRED) == R_REQUIRED ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
	RecWrite(c, VCU_START, s, c->Found, c->Ranges, c->Interrupts, unknown);
	DevinfoRead(c);
	if (NT_SUCCESS(s)) {
		NTSTATUS power = SpmConnect(c);

		RecWrite(c, VCU_SPM_LEASE, power, c->Power.Header.Version, c->ParentHeld, 0, 0);
		if (power == STATUS_SUCCESS) {
			SmiRecord(c, raw, translated);
			MmuPrepare(c, raw, translated);
		}
	}
	return s;
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);
	NTSTATUS mmu, power, result;
	int cleanup;

	UNREFERENCED_PARAMETER(translated);
	KeWaitForSingleObject(&c->SessionLock, Executive, KernelMode, FALSE, NULL);
	KeWaitForSingleObject(&c->CodecLock, Executive, KernelMode, FALSE, NULL);
	c->CodecReady = FALSE;
	GceCancel(c, TRUE, TRUE);
	KeWaitForSingleObject(&c->BufferLock, Executive, KernelMode, FALSE, NULL);
	c->DmaReady = FALSE;
	CloseCodecIrqs(c);
	mmu = MmuRelease(c);
	cleanup = DropBuffers(c);
	power = c->RetainDma || c->Codec.faulted || c->Codec.floor_uv ? STATUS_DEVICE_BUSY : SpmClose(c);
	if (power != STATUS_SUCCESS) {
		/* The provider retains an unreleased or quarantined token.
		 * Drop our interface reference so provider withdrawal can finish. */
		SpmDetach(c);
		RecWrite(c, VCU_SPM_LEASE, power, 0, c->ParentHeld, 0, 0);
	}
	for (ULONG i = 0; i < VCU_VDEC_MMIO_PAGE_COUNT; ++i) {
		if (c->VdecCpuRegs[i] && !VdecRegAlias(i))
			MmUnmapIoSpace(c->VdecCpuRegs[i], VCU_REGISTER_BYTES);
		c->VdecCpuRegs[i] = NULL;
	}
	for (ULONG i = 0; i < CODEC_ENGINES; ++i) {
		if (c->CodecGates[i])
			MmUnmapIoSpace(c->CodecGates[i], VCU_REGISTER_BYTES);
		c->CodecGates[i] = NULL;
		for (ULONG page = 0; page < CODEC_IRQ_PAGES; ++page) {
			if (c->CodecIrq[i].Regs[page])
				MmUnmapIoSpace(c->CodecIrq[i].Regs[page], VCU_REGISTER_BYTES);
			c->CodecIrq[i].Regs[page] = NULL;
		}
	}
	if (c->Gce.Registers) {
		MmUnmapIoSpace(c->Gce.Registers, VCU_REGISTER_BYTES);
		c->Gce.Registers = NULL;
	}
	if (c->Gce.Packet && !c->Gce.Unsafe) {
		c->Gce.Adapter->DmaOperations->FreeCommonBuffer(c->Gce.Adapter, GCE_PACKET_BYTES, c->Gce.PacketBus,
							       c->Gce.Packet, FALSE);
		c->Gce.Packet = NULL;
	}
	if (c->Gce.Adapter && !c->Gce.Unsafe && !c->RetainDma && !cleanup) {
		c->Gce.Adapter->DmaOperations->PutDmaAdapter(c->Gce.Adapter);
		c->Gce.Adapter = NULL;
	}
	KeReleaseMutex(&c->BufferLock, FALSE);
	KeReleaseMutex(&c->CodecLock, FALSE);
	KeReleaseMutex(&c->SessionLock, FALSE);

	result = c->D0StopStatus != STATUS_SUCCESS ? c->D0StopStatus : mmu != STATUS_SUCCESS ? mmu : power;
	RecWrite(c, VCU_STOP, result, c->Core.sends, c->Core.timeouts, c->Hellos, (ULONG)cleanup);
	KeWaitForSingleObject(&c->RecLock, Executive, KernelMode, FALSE, NULL);
	if (c->Rec) {
		ExFreePoolWithTag(c->Rec, TAG);
		c->Rec = NULL;
	}
	KeReleaseMutex(&c->RecLock, FALSE);
	return result;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	WDF_PNPPOWER_EVENT_CALLBACKS pnp;
	WDF_FILEOBJECT_CONFIG fo;
	WDF_OBJECT_ATTRIBUTES fileAttrs;
	WDF_OBJECT_ATTRIBUTES attr;
	WDF_IO_QUEUE_CONFIG q;
	WDF_QUERY_INTERFACE_CONFIG qi;
	WDF_WORKITEM_CONFIG irqWork;
	WDF_TIMER_CONFIG gceTimer, irqTimer;
	WDFWORKITEM faultWork = NULL;
	UNICODE_STRING ref;
	DEVICE_CONTEXT *c;
	WDFDEVICE device;
	NTSTATUS s;
	ULONG i;

	UNREFERENCED_PARAMETER(driver);
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
	pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
	pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
	pnp.EvtDeviceD0Entry = EvtD0Entry;
	pnp.EvtDeviceD0EntryPostInterruptsEnabled = EvtCodecInterruptsStarted;
	pnp.EvtDeviceD0ExitPreInterruptsDisabled = EvtCodecInterruptsStopping;
	pnp.EvtDeviceD0Exit = EvtD0Exit;
	pnp.EvtDeviceSurpriseRemoval = EvtSurpriseRemoval;
	pnp.EvtDeviceQueryStop = EvtQueryStopRemove;
	pnp.EvtDeviceQueryRemove = EvtQueryStopRemove;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
	WDF_FILEOBJECT_CONFIG_INIT(&fo, EvtFileCreate, WDF_NO_EVENT_CALLBACK, EvtFileCleanup);
	WDF_OBJECT_ATTRIBUTES_INIT(&fileAttrs);
	fileAttrs.ExecutionLevel = WdfExecutionLevelPassive;
	WdfDeviceInitSetFileObjectConfig(init, &fo, &fileAttrs);
	WdfDeviceInitSetIoInCallerContextCallback(init, EvtIoInCallerContext);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
	attr.EvtCleanupCallback = EvtDeviceCleanup;
	s = WdfDeviceCreate(&init, &attr, &device);
	if (!NT_SUCCESS(s))
		return s;
	c = Ctx(device);
	c->Device = device;
	c->DisplayPortCalls = DISPLAY_PORTS_CLOSED;
	for (i = 0; i < VCU_SLOTS; i++)
		KeInitializeEvent(&c->Slot[i], SynchronizationEvent, FALSE);
	for (i = 0; i < VCU_CODEC_MAX; i++)
		ExInitializeFastMutex(&c->InstLock[i]);
	KeInitializeEvent(&c->Never, NotificationEvent, FALSE);
	KeInitializeMutex(&c->RecLock, 0);
	KeInitializeMutex(&c->BufferLock, 0);
	ExInitializeFastMutex(&c->MmuLock);
	ExInitializeFastMutex(&c->DecoderLock);
	ExInitializeFastMutex(&c->EncoderLock);
	KeInitializeMutex(&c->SessionLock, 0);
	KeInitializeMutex(&c->CodecLock, 0);
	c->Codec.ops = &CodecOps;
	c->Codec.ctx = c;
	c->Gce.Io = (struct vcu_gce_io){&c->Gce, GceRead, GceWrite, MmuDelay, MmuSync};
	c->Gce.Hw.io = &c->Gce.Io;
	for (i = 0; i < GCE_JOBS; i++)
		KeInitializeEvent(&c->Gce.Jobs[i].Completion, NotificationEvent, FALSE);
	WDF_TIMER_CONFIG_INIT(&gceTimer, EvtGceTimer);
	gceTimer.AutomaticSerialization = FALSE;
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = device;
	attr.ExecutionLevel = WdfExecutionLevelPassive;
	if (!NT_SUCCESS(WdfTimerCreate(&gceTimer, &attr, &c->Gce.Timer)))
		c->Gce.Timer = NULL;
	WDF_TIMER_CONFIG_INIT(&irqTimer, EvtMmuIrqTimer);
	irqTimer.AutomaticSerialization = FALSE;
	s = WdfTimerCreate(&irqTimer, &attr, &c->MmuIrqTimer);
	if (!NT_SUCCESS(s))
		return s;

	WDF_WORKITEM_CONFIG_INIT(&irqWork, EvtCodecIrqFault);
	irqWork.AutomaticSerialization = FALSE;
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = device;
	if (!NT_SUCCESS(WdfWorkItemCreate(&irqWork, &attr, &faultWork)))
		faultWork = NULL;
	for (i = 0; i < CODEC_ENGINES; i++) {
		VCU_CODEC_IRQ *irq = &c->CodecIrq[i];

		irq->Engine = (enum codec_engine)i;
		irq->Removed = &c->SurpriseRemoved;
		irq->FaultWork = faultWork;
		ExInitializeFastMutex(&irq->Lock);
	}
	vcu_core_init(&c->Core, &OsOps, c);
	vdec_core_init(&c->Decoder, &c->Core, &DecoderOps, c);
	venc_core_init(&c->Encoder, &c->Core, &EncoderOps, c);

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q, WdfIoQueueDispatchParallel);
	q.EvtIoDeviceControl = EvtIoDeviceControl;
	s = WdfIoQueueCreate(device, &q, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	if (!NT_SUCCESS(s))
		return s;
	s = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MTKVCU, NULL);
	if (!NT_SUCCESS(s))
		return s;
	RtlInitUnicodeString(&ref, MTK_VDEC_REFERENCE);
	s = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MTK_VDEC, &ref);
	if (!NT_SUCCESS(s))
		return s;
	RtlInitUnicodeString(&ref, MTK_VENC_REFERENCE);
	s = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MTK_VENC, &ref);
	if (!NT_SUCCESS(s))
		return s;

	/* The display IOMMU lease. */
	c->Lease.Header.Size = sizeof(c->Lease);
	c->Lease.Header.Version = MTK_MM_IOMMU_DISPLAY_VERSION;
	c->Lease.Header.Context = c;
	c->Lease.Header.InterfaceReference = LeaseReference;
	c->Lease.Header.InterfaceDereference = LeaseDereference;
	c->Lease.Acquire = LeaseAcquire;
	c->Lease.Map = LeaseMap;
	c->Lease.Unmap = LeaseUnmap;
	c->Lease.Invalidate = LeaseInvalidate;
	c->Lease.Ports = LeasePorts;
	c->Lease.Faults = LeaseFaults;
	c->Lease.Release = LeaseRelease;
	WDF_QUERY_INTERFACE_CONFIG_INIT(&qi, (PINTERFACE)&c->Lease, &GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1, NULL);
	s = WdfDeviceAddQueryInterface(device, &qi);
	if (!NT_SUCCESS(s))
		return s;
	RtlInitUnicodeString(&ref, MTK_MM_IOMMU_REFERENCE);
	return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MTK_MM_IOMMU, &ref);
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path)
{
	WDF_DRIVER_CONFIG cfg;

	WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
	return WdfDriverCreate(obj, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
