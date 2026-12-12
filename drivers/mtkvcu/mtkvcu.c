// SPDX-License-Identifier: GPL-2.0
/*
 * mtkvcu: the kernel side of /dev/vcu for the MT6789's video codec on
 * Windows (docs/MT6789-VIDEO.md). The stock codec daemon runs in the
 * codec service (vcodec/host) and talks to this driver as it talks to
 * mtk_vcu on Android.
 *
 * It does the IPI contract (vcu_core.c, the same code the host tests
 * run), takes the daemon's shared memory, keeps the record, and checks the
 * ACPI resources. It never maps or touches a codec register: that needs
 * VDEC and VENC powered, which needs SPM0's codec lease, which MtkSpm does
 * not have yet. Until then IOCTL_MTKVCU_MAP and the buffer, cache and GCE
 * calls are refused, and the daemon gets the error the Linux driver would
 * give for a call it cannot serve.
 *
 * It also owns the multimedia IOMMU and the SMI larbs (mmu_core.c, the
 * same code tests/mtkvcu-host runs), which sit in the DISP domain, not the
 * codecs': it takes the IOMMU when the firmware left no table in use, and
 * leases the display a window of it (MtkMmIommuInterface.h). Until MtkSpm
 * reports DISP's power to it, DISP is taken to be on whenever the panel
 * is, which the firmware's display handoff requires.
 *
 * At each start it evaluates VCU0's DVIN, LK's devinfo as the firmware
 * republishes it (vcu_devinfo.h), and gives it to the service, which
 * serves it to the stock files as their device tree property.
 *
 * Decode requests come from maliwddm in decode sessions, kernel-mode opens
 * of MTK_VDEC_INTERFACE_GUID (video/mtk/mtk_vdec_kmd.h). Without the codec
 * lease a decoder cannot be opened: IOCTL_MTK_VDEC_OPEN fails and the
 * record says so.
 */
#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>
#include "vcu_core.h"
#include "mmu_core.h"
#include "vcu_devinfo.h"
#include "mtkvcu_ioctl.h"
#include "MtkMmIommuInterface.h"
#include "../../video/mtk/mtk_vdec_kmd.h"

#define TAG 'uCtM'

static const GUID GUID_DEVINTERFACE_MTKVCU = MTKVCU_INTERFACE_GUID_INIT;
static UNICODE_STRING IommuRef = RTL_CONSTANT_STRING(L"\\" MTK_MM_IOMMU_REFERENCE);
static const GUID GUID_DEVINTERFACE_MTK_VDEC = MTK_VDEC_INTERFACE_GUID_INIT;
static UNICODE_STRING VdecRef = RTL_CONSTANT_STRING(L"\\" MTK_VDEC_REFERENCE);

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
};
#define NRANGES (sizeof(known_ranges) / sizeof(known_ranges[0]))
#define R_IOMMU 6
#define R_LARB0 8
#define R_LARB1 9
#define IOMMU_GSIV 335

/* The IOMMU's tables: one physically contiguous, write-combined block,
 * below 2^35 (the walker's reach), holding the 64 KiB first level on a
 * 64 KiB boundary, the pool of second levels and the page faulting
 * accesses go to. 256 second levels cover 256 MiB: the display's window
 * and framebuffer. */
#define L2_POOL 256u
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
	VCU_MAP = 0xE9,
	VCU_LEASE = 0xEA,
	VCU_DEVINFO = 0xEB,
	VCU_DECODE = 0xEC,
	VCU_STOP = 0xEF,
};

/* VCU_IOMMU's events (V[0] bits 7:0; bit 8: DISP taken to be on) */
enum {
	IO_EV_BOOT = 0,		/* PT_BASE, CTRL, INT_CONTROL0 | INT_MAIN_CONTROL << 16 */
	IO_EV_BOOT_PORTS = 1,	/* larb0 ports 1 | 2 << 16, larb1 ports 0 | 1 << 16, FAULT_ST1 */
	IO_EV_TAKEN = 2,	/* PT_BASE written, table PA high, second levels */
	IO_EV_RUNNING = 3,	/* a table in use: left alone, no lease */
	IO_EV_RESTORED = 4,	/* PT_BASE read back */
	IO_EV_STOP = 5,		/* faults, last FAULT_ST1, last fault VA */
	IO_EV_NO_TABLE = 6,	/* the tables could not be allocated */
	IO_EV_NO_IRQ = 7,	/* no GSIV 335 to connect: interrupts, first and last raw vector */
};
#define IO_DISP_ASSUMED 0x100u

/* VCU_LEASE's events (V[0]) */
enum { LEASE_ACQUIRE = 1, LEASE_RELEASE = 2 };

/* VCU_DECODE's events (V[0]); the first 8 refusals are recorded, then every
 * 64th */
enum { VDEC_EV_OPEN = 1 };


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

typedef struct {
	WDFDEVICE Device;
	struct vcu_core Core;
	KEVENT Slot[VCU_SLOTS];
	FAST_MUTEX InstLock[VCU_CODEC_MAX];
	KEVENT Never;
	ULONG Found;
	ULONG Ranges, Interrupts;
	WDFFILEOBJECT Service;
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
	struct mmu_core Mmu;
	struct mmu_boot Boot;
	unsigned short L2Of[MMU_L1_ENTRIES];
	uint8_t L2Used[L2_POOL];
	MTK_MM_IOMMU_DISPLAY_INTERFACE Lease;
	volatile LONG LeaseRefs;
	/* LK's devinfo from DVIN; DevinfoLen 0: none */
	UCHAR Devinfo[VCU_DEVINFO_MAX_BYTES];
	ULONG DevinfoLen;
	volatile LONG VdecRefused;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, Ctx)

static UNICODE_STRING RecName = RTL_CONSTANT_STRING(L"Mt6789Record");

static void RecWrite(DEVICE_CONTEXT *c, USHORT step, NTSTATUS status, ULONG v0, ULONG v1, ULONG v2, ULONG v3)
{
	RECORD *r = c->Rec;
	REC_ENTRY *e;
	WDFKEY key;

	if (!r || KeGetCurrentIrql() != PASSIVE_LEVEL)
		return;
	KeWaitForSingleObject(&c->RecLock, Executive, KernelMode, FALSE, NULL);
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
	c->Rec = r;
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
	default:
		return STATUS_DEVICE_NOT_READY;
	}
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
	s = MmuStatus(mmu_disp_acquire(&c->Mmu, FbPa, FbBytes, &token, &base, &size));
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
	s = MmuStatus(mmu_disp_map(&c->Mmu, Token, Iova, (const uint64_t *)Pfn, Pages));
	ExReleaseFastMutex(&c->MmuLock);
	return s;
}

static VOID NTAPI LeaseUnmap(PVOID ctx, ULONGLONG Token, ULONG Iova, ULONG Pages)
{
	DEVICE_CONTEXT *c = ctx;

	ExAcquireFastMutex(&c->MmuLock);
	mmu_disp_unmap(&c->Mmu, Token, Iova, Pages);
	ExReleaseFastMutex(&c->MmuLock);
}

static NTSTATUS NTAPI LeaseInvalidate(PVOID ctx, ULONGLONG Token, ULONG Iova, ULONG Bytes)
{
	DEVICE_CONTEXT *c = ctx;
	NTSTATUS s;

	ExAcquireFastMutex(&c->MmuLock);
	s = MmuStatus(mmu_disp_invalidate(&c->Mmu, Token, Iova, Bytes));
	ExReleaseFastMutex(&c->MmuLock);
	return s;
}

/* Up to the display's interrupt: register writes only, no lock. */
static NTSTATUS NTAPI LeasePorts(PVOID ctx, ULONGLONG Token, ULONG Ovl, BOOLEAN Translate)
{
	return MmuStatus(mmu_disp_ports(&((DEVICE_CONTEXT *)ctx)->Mmu, Token, Ovl, Translate != FALSE));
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
	mine = c->Mmu.owned && d.held && d.token == Token;
	mmu_disp_release(&c->Mmu, Token);
	ExReleaseFastMutex(&c->MmuLock);
	if (mine && KeGetCurrentIrql() == PASSIVE_LEVEL)
		RecWrite(c, VCU_LEASE, STATUS_SUCCESS, LEASE_RELEASE, d.maps | d.unmaps << 16,
			 d.invalidates | d.timeouts << 16, (ULONG)d.faults | d.switches << 16);
}

static BOOLEAN EvtMmuIsr(WDFINTERRUPT irq, ULONG msg)
{
	UNREFERENCED_PARAMETER(msg);
	return mmu_isr(&Ctx(WdfInterruptGetDevice(irq))->Mmu) ? TRUE : FALSE;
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
		high.QuadPart = (LONGLONG)(MMU_PA_LIMIT - 1);
		skip.QuadPart = 0;
		c->Table = MmAllocateContiguousMemorySpecifyCache(TABLE_BYTES, low, high, skip, MmWriteCombined);
		if (!c->Table) {
			RecWrite(c, VCU_IOMMU, STATUS_INSUFFICIENT_RESOURCES, IO_EV_NO_TABLE | IO_DISP_ASSUMED,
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
	RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_BOOT | IO_DISP_ASSUMED, b->pt_base, b->ctrl,
		 (b->int_control0 & 0xffff) | b->int_main << 16);
	RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_BOOT_PORTS | IO_DISP_ASSUMED,
		 (b->port[0] & 0xffff) | b->port[1] << 16, (b->port[2] & 0xffff) | b->port[3] << 16, b->fault_st1);
	if (mmu_verdict(b) != MMU_VERDICT_OWN) {
		RecWrite(c, VCU_IOMMU, STATUS_DEVICE_BUSY, IO_EV_RUNNING | IO_DISP_ASSUMED, b->pt_base,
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
		cfg.InterruptRaw = r;
		cfg.InterruptTranslated = WdfCmResourceListGetDescriptor(translated, i);
		if (NT_SUCCESS(WdfInterruptCreate(c->Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, &irq)))
			c->MmuMine = TRUE;
		break;
	}
	if (!c->MmuMine)
		RecWrite(c, VCU_IOMMU, STATUS_NOT_FOUND, IO_EV_NO_IRQ | IO_DISP_ASSUMED, seen, first, last);
}

static NTSTATUS EvtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	DEVICE_CONTEXT *c = Ctx(device);
	BOOLEAN was;
	int r;

	/* Taken at the first entry, restored at every later one: DISP is
	 * taken to be on (MtkSpm does not report its power yet), so the IOMMU
	 * kept its state through our own Dx, and restoring is harmless. */
	UNREFERENCED_PARAMETER(previous);
	if (!c->MmuMine)
		return STATUS_SUCCESS;
	ExAcquireFastMutex(&c->MmuLock);
	was = c->Mmu.owned != 0;
	r = was ? mmu_restore(&c->Mmu) : mmu_take(&c->Mmu, &c->Boot);
	ExReleaseFastMutex(&c->MmuLock);
	if (!was)
		RecWrite(c, VCU_IOMMU, MmuStatus(r), IO_EV_TAKEN | IO_DISP_ASSUMED, mmu_ttbr(c->Mmu.l1_pa),
			 (ULONG)(c->Mmu.l1_pa >> 32), L2_POOL);
	else
		RecWrite(c, VCU_IOMMU, MmuStatus(r), IO_EV_RESTORED | IO_DISP_ASSUMED,
			 MmuRd(c, MMU_BLK_IOMMU, MMU_PT_BASE), 0, 0);
	return STATUS_SUCCESS;
}

static void MmuRelease(DEVICE_CONTEXT *c)
{
	ULONG i;

	if (c->Mmu.owned) {
		ExAcquireFastMutex(&c->MmuLock);
		mmu_drop(&c->Mmu);
		ExReleaseFastMutex(&c->MmuLock);
		RecWrite(c, VCU_IOMMU, STATUS_SUCCESS, IO_EV_STOP | IO_DISP_ASSUMED, c->Mmu.faults, c->Mmu.last_st1,
			 c->Mmu.last_va);
	}
	c->MmuMine = FALSE;
	for (i = 0; i < MMU_BLKS; i++) {
		if (c->Regs[i])
			MmUnmapIoSpace(c->Regs[i], 0x1000);
		c->Regs[i] = NULL;
	}
	/* Only a surprise removal gets here with the lease referenced (the
	 * query callbacks below refuse otherwise): its calls fail from here on
	 * (mmu_drop), and the tables stay until the device goes. */
	if (c->Table && !InterlockedCompareExchange(&c->LeaseRefs, 0, 0)) {
		MmFreeContiguousMemorySpecifyCache(c->Table, TABLE_BYTES, MmWriteCombined);
		c->Table = NULL;
	}
}

/* The display holds the lease's interface from another device stack: the
 * device stays while it does. */
static NTSTATUS EvtQueryStopRemove(WDFDEVICE device)
{
	return InterlockedCompareExchange(&Ctx(device)->LeaseRefs, 0, 0) ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

static VOID EvtDeviceCleanup(WDFOBJECT device)
{
	DEVICE_CONTEXT *c = Ctx(device);

	if (c->Table)
		MmFreeContiguousMemorySpecifyCache(c->Table, TABLE_BYTES, MmWriteCombined);
	c->Table = NULL;
}

/* The service's calls. */
static int32_t VcuCall(DEVICE_CONTEXT *c, struct mtkvcu_call *call)
{
	struct share_obj *obj = (struct share_obj *)call->arg;
	int r;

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
		/* Buffers, cache maintenance and GCE need the IOMMU and power. */
		return -95; /* EOPNOTSUPP */
	}
}

static NTSTATUS TakeShmem(DEVICE_CONTEXT *c, const struct mtkvcu_shmem *s)
{
	PMDL mdl;
	PVOID kva;

	if (c->ShmemMdl)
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

static BOOLEAN IsVdecSession(WDFFILEOBJECT file)
{
	PUNICODE_STRING name = file ? WdfFileObjectGetFileName(file) : NULL;

	return name && RtlEqualUnicodeString(name, &VdecRef, TRUE);
}

/* A decode session's call (mtk_vdec_kmd.h), from maliwddm in kernel mode. */
static void VdecCall(DEVICE_CONTEXT *c, WDFREQUEST request, ULONG code)
{
	NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
	PVOID in = NULL;

	if (WdfRequestGetRequestorMode(request) != KernelMode) {
		WdfRequestComplete(request, STATUS_ACCESS_DENIED);
		return;
	}
	if (code == IOCTL_MTK_VDEC_OPEN) {
		s = WdfRequestRetrieveInputBuffer(request, sizeof(MTK_VDEC_OPEN_IN), &in, NULL);
		if (NT_SUCCESS(s)) {
			const MTK_VDEC_OPEN_IN *o = in;
			LONG n = InterlockedIncrement(&c->VdecRefused);

			/* No codec lease on SPM0 (section 7): VDEC cannot be
			 * powered, so there is no decoder to open. */
			s = STATUS_DEVICE_NOT_READY;
			if (n <= 8 || n % 64 == 0)
				RecWrite(c, VCU_DECODE, s, VDEC_EV_OPEN, o->Codec, (o->Width & 0xFFFF) | o->Height << 16,
					 (ULONG)n);
		}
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
	if (IsVdecSession(WdfRequestGetFileObject(request))) {
		VdecCall(c, request, p.Parameters.DeviceIoControl.IoControlCode);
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

			call->result = VcuCall(c, call);
			info = sizeof(*call);
		}
		break;
	case IOCTL_MTKVCU_SHMEM:
		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_shmem), &in, NULL);
		if (NT_SUCCESS(s))
			s = TakeShmem(c, in);
		break;
	case IOCTL_MTKVCU_MAP:
		s = WdfRequestRetrieveInputBuffer(request, sizeof(struct mtkvcu_map), &in, NULL);
		if (NT_SUCCESS(s)) {
			const struct mtkvcu_map *m = in;

			/* No codec power yet: a register access would stall the bus. */
			s = STATUS_DEVICE_NOT_READY;
			RecWrite(c, VCU_MAP, s, (ULONG)m->offset, (ULONG)m->len, 0, 0);
		}
		break;
	case IOCTL_MTKVCU_DEVINFO:
		s = STATUS_SUCCESS;
		if (c->DevinfoLen) {
			s = WdfRequestRetrieveOutputBuffer(request, c->DevinfoLen, &out, NULL);
			if (NT_SUCCESS(s)) {
				RtlCopyMemory(out, c->Devinfo, c->DevinfoLen);
				info = c->DevinfoLen;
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

	/* The IOMMU lease's interface (kernel-mode opens, for
	 * IRP_MN_QUERY_INTERFACE) and decode sessions (maliwddm's) are not
	 * the codec service. */
	if (name && (RtlEqualUnicodeString(name, &IommuRef, TRUE) || RtlEqualUnicodeString(name, &VdecRef, TRUE))) {
		WdfRequestComplete(request, WdfRequestGetRequestorMode(request) == KernelMode ? STATUS_SUCCESS
											 : STATUS_ACCESS_DENIED);
		return;
	}
	/* One codec service at a time. */
	if (InterlockedCompareExchangePointer((PVOID volatile *)&c->Service, file, NULL) != NULL)
		s = STATUS_SHARING_VIOLATION;
	else
		RecWrite(c, VCU_SERVICE, s, HandleToULong(PsGetCurrentProcessId()), 1, 0, 0);
	WdfRequestComplete(request, s);
}

static VOID EvtFileCleanup(WDFFILEOBJECT file)
{
	DEVICE_CONTEXT *c = Ctx(WdfFileObjectGetDevice(file));

	if (c->Service != file)
		return;
	vcu_core_daemon_gone(&c->Core);
	DropShmem(c);
	RecWrite(c, VCU_SERVICE, STATUS_SUCCESS, HandleToULong(PsGetCurrentProcessId()), 0, c->Core.sends,
		 c->Core.timeouts);
	InterlockedExchangePointer((PVOID volatile *)&c->Service, NULL);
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
	const uint8_t *data;
	uint32_t len;
	int32_t size;
	ULONG kind = VCU_DEVINFO_BAD, word = 0;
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
			if (vcu_acpi_buffer(out, (uint32_t)got, &data, &len)) {
				s = STATUS_INVALID_PARAMETER;
			} else {
				size = vcu_devinfo_size(data, len);
				if (size < 0) {
					s = STATUS_INVALID_PARAMETER;
				} else if (size == 0) {
					kind = VCU_DEVINFO_NONE;
				} else {
					RtlCopyMemory(c->Devinfo, data, (size_t)size);
					c->DevinfoLen = (ULONG)size;
					kind = VCU_DEVINFO_SERVED;
				}
			}
		}
		ExFreePoolWithTag(out, TAG);
	}
	if (c->DevinfoLen >= 4 + 4 * (VCU_DEVINFO_CODEC_WORD + 1))
		word = vcu_devinfo_le32(c->Devinfo + 4 + 4 * VCU_DEVINFO_CODEC_WORD);
	RecWrite(c, VCU_DEVINFO, s, kind, c->DevinfoLen,
		 c->DevinfoLen ? vcu_devinfo_le32(c->Devinfo) : 0, word);
}

static NTSTATUS EvtPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);
	ULONG i, k, unknown = 0;
	NTSTATUS s;

	RecOpen(c);
	for (i = 0; i < WdfCmResourceListGetCount(translated); i++) {
		PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);

		if (d->Type == CmResourceTypeInterrupt) {
			c->Interrupts++;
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
		if (k == R_IOMMU || k == R_LARB0 || k == R_LARB1) {
			unsigned blk = k == R_IOMMU ? MMU_BLK_IOMMU : k == R_LARB0 ? MMU_BLK_LARB0 : MMU_BLK_LARB1;

			/* Bank 0's page of the IOMMU; the secure banks are not ours. */
			if (!c->Regs[blk])
				c->Regs[blk] = MmMapIoSpaceEx(d->u.Memory.Start, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
		}
	}
	s = c->Found == (1u << NRANGES) - 1 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
	RecWrite(c, VCU_START, s, c->Found, c->Ranges, c->Interrupts, unknown);
	/* MtkSpm has no codec lease yet (docs/MT6789-VIDEO.md section 7). */
	RecWrite(c, VCU_SPM_LEASE, STATUS_NOT_FOUND, 0, 0, 0, 0);
	DevinfoRead(c);
	if (NT_SUCCESS(s))
		MmuPrepare(c, raw, translated);
	return s;
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);

	UNREFERENCED_PARAMETER(translated);
	MmuRelease(c);
	RecWrite(c, VCU_STOP, STATUS_SUCCESS, c->Core.sends, c->Core.timeouts, c->Hellos, 0);
	if (c->Rec) {
		ExFreePoolWithTag(c->Rec, TAG);
		c->Rec = NULL;
	}
	return STATUS_SUCCESS;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	WDF_PNPPOWER_EVENT_CALLBACKS pnp;
	WDF_FILEOBJECT_CONFIG fo;
	WDF_OBJECT_ATTRIBUTES attr;
	WDF_IO_QUEUE_CONFIG q;
	WDF_QUERY_INTERFACE_CONFIG qi;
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
	pnp.EvtDeviceQueryStop = EvtQueryStopRemove;
	pnp.EvtDeviceQueryRemove = EvtQueryStopRemove;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
	WDF_FILEOBJECT_CONFIG_INIT(&fo, EvtFileCreate, WDF_NO_EVENT_CALLBACK, EvtFileCleanup);
	WdfDeviceInitSetFileObjectConfig(init, &fo, WDF_NO_OBJECT_ATTRIBUTES);
	WdfDeviceInitSetIoInCallerContextCallback(init, EvtIoInCallerContext);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
	attr.EvtCleanupCallback = EvtDeviceCleanup;
	s = WdfDeviceCreate(&init, &attr, &device);
	if (!NT_SUCCESS(s))
		return s;
	c = Ctx(device);
	c->Device = device;
	for (i = 0; i < VCU_SLOTS; i++)
		KeInitializeEvent(&c->Slot[i], SynchronizationEvent, FALSE);
	for (i = 0; i < VCU_CODEC_MAX; i++)
		ExInitializeFastMutex(&c->InstLock[i]);
	KeInitializeEvent(&c->Never, NotificationEvent, FALSE);
	KeInitializeMutex(&c->RecLock, 0);
	ExInitializeFastMutex(&c->MmuLock);
	vcu_core_init(&c->Core, &OsOps, c);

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
