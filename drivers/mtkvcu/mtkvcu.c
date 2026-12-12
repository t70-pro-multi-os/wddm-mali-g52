// SPDX-License-Identifier: GPL-2.0
/*
 * mtkvcu: the kernel side of /dev/vcu for the MT6789's video codec on
 * Windows (docs/MT6789-VIDEO.md). The stock codec daemon runs in the
 * codec service (vcodec/host) and talks to this driver as it talks to
 * mtk_vcu on Android.
 *
 * This first part does the IPI contract (vcu_core.c, the same code the
 * host tests run), takes the daemon's shared memory, keeps the record,
 * and checks the ACPI resources. It never maps or touches a codec
 * register: that needs VDEC and VENC powered, which needs SPM0's codec
 * lease, which MtkSpm does not have yet. Until then IOCTL_MTKVCU_MAP and
 * the buffer, cache and GCE calls are refused, and the daemon gets the
 * error the Linux driver would give for a call it cannot serve.
 */
#include <ntddk.h>
#include <wdf.h>
#include "vcu_core.h"
#include "mtkvcu_ioctl.h"

#define TAG 'uCtM'

static const GUID GUID_DEVINTERFACE_MTKVCU = MTKVCU_INTERFACE_GUID_INIT;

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
};
#define NRANGES (sizeof(known_ranges) / sizeof(known_ranges[0]))

/* The record: docs/MT6789-RECORD.md's layout, writer 'V'. */
#define REC_MAGIC 0x47523754u
#define REC_ENTRIES 511
#define REC_BEGIN 0x8000
enum {
	VCU_START = 0xE0,
	VCU_SPM_LEASE = 0xE1,
	VCU_SERVICE = 0xE5,
	VCU_HELLO = 0xE6,
	VCU_MAP = 0xE9,
	VCU_STOP = 0xEF,
};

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
	NTSTATUS s = STATUS_SUCCESS;

	/* The INF makes the device exclusive; this is the second lock. */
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

static NTSTATUS EvtPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);
	ULONG i, k, unknown = 0;
	NTSTATUS s;

	UNREFERENCED_PARAMETER(raw);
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
	}
	s = c->Found == (1u << NRANGES) - 1 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
	RecWrite(c, VCU_START, s, c->Found, c->Ranges, c->Interrupts, unknown);
	/* MtkSpm has no codec lease yet (docs/MT6789-VIDEO.md section 7). */
	RecWrite(c, VCU_SPM_LEASE, STATUS_NOT_FOUND, 0, 0, 0, 0);
	return s;
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *c = Ctx(device);

	UNREFERENCED_PARAMETER(translated);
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
	DEVICE_CONTEXT *c;
	WDFDEVICE device;
	NTSTATUS s;
	ULONG i;

	UNREFERENCED_PARAMETER(driver);
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
	pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
	pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
	WDF_FILEOBJECT_CONFIG_INIT(&fo, EvtFileCreate, WDF_NO_EVENT_CALLBACK, EvtFileCleanup);
	WdfDeviceInitSetFileObjectConfig(init, &fo, WDF_NO_OBJECT_ATTRIBUTES);
	WdfDeviceInitSetIoInCallerContextCallback(init, EvtIoInCallerContext);
	WdfDeviceInitSetExclusive(init, TRUE);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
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
	vcu_core_init(&c->Core, &OsOps, c);

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q, WdfIoQueueDispatchParallel);
	q.EvtIoDeviceControl = EvtIoDeviceControl;
	s = WdfIoQueueCreate(device, &q, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	if (!NT_SUCCESS(s))
		return s;
	return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MTKVCU, NULL);
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path)
{
	WDF_DRIVER_CONFIG cfg;

	WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
	return WdfDriverCreate(obj, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
