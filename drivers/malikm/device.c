// SPDX-License-Identifier: GPL-2.0
/*
 * KMDF plumbing for malikm. It binds HANA678E on MT6789, or RKCP7402 and
 * RKCP6402 on Rockchip, and hands requests to uapi.c in the caller's thread.
 * Progress and counters go to the device's registry key.
 */
#include "malikm.h"
#ifdef MALI_SOC_MT6789
#include "../common/mt6789.h"
#elif defined(MALI_SOC_RK3576)
#include "../common/malisoc_km.h"
#endif

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MkEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE MkEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE MkEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY MkEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT MkEvtD0Exit;
EVT_WDF_INTERRUPT_ISR MkEvtIsr;
EVT_WDF_INTERRUPT_DPC MkEvtDpc;
EVT_WDF_IO_IN_CALLER_CONTEXT MkEvtIoInCallerContext;
EVT_WDF_DEVICE_FILE_CREATE MkEvtFileCreate;
EVT_WDF_FILE_CLEANUP MkEvtFileCleanup;

BOOLEAN MkEvtIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    PDEVICE_CONTEXT dev = GetDeviceContext(WdfInterruptGetDevice(Interrupt));
    if (!MkIsr(&dev->Gpu))
        return FALSE;
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID MkEvtDpc(WDFINTERRUPT Interrupt, WDFOBJECT Device)
{
    UNREFERENCED_PARAMETER(Interrupt);
    KeSetEvent(&GetDeviceContext((WDFDEVICE)Device)->JobIrqEvent, 0, FALSE);
}

#ifdef MALI_SOC_MT6789
/* The MT6789's GPU0 lists the Mali, MFG_TOP and display blocks; each range
 * is taken by its address (mt6789.h MtResPick). The GPU's power comes from
 * SPM0's MFG lease: taken here, entered around each power sequence. Every
 * step goes to the record in Device Parameters (docs/MT6789-RECORD.md). */
typedef struct _MK_MT6789 {
    MT_REC Rec;
    MT_HOST Host;
} MK_MT6789;

#define MK_MT_TAG               '9tkM'

/* "<service key>\Parameters", from DriverEntry: where the start guard's
 * override is (mt6789.h). Empty if it did not fit. */
static WCHAR MkParamsBuf[256];
static UNICODE_STRING MkParamsPath;

static NTSTATUS MtPrepare(WDFDEVICE Device, PDEVICE_CONTEXT Dev, WDFCMRESLIST Translated)
{
    MT_RES res[16];
    MT_RES_PICK pick;
    PHYSICAL_ADDRESS gpu, top;
    ULONG n = 0, total = 0, count = WdfCmResourceListGetCount(Translated);
    NTSTATUS st;

    Dev->Mt = (MK_MT6789 *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MK_MT6789), MK_MT_TAG);
    if (Dev->Mt == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    MtRecOpen(&Dev->Mt->Rec, WdfDeviceWdmGetPhysicalDevice(Device), WdfDeviceWdmGetDeviceObject(Device), 'K');
    MtRecPut(&Dev->Mt->Rec, MT_STEP_START, STATUS_SUCCESS, count, 0, 0, 0);
    /* A power sequence that hung the SoC at an earlier start is not run
     * again unless asked, and while the probation is set this start is
     * counted and refused at its limit: the start fails here, before SPM0
     * or MFG_TOP is touched (mt6789.h, the start guard). */
    st = MtGuardStart(&Dev->Mt->Rec, &MkParamsPath);
    MkLog(Dev, L"Mt6789Guard", NT_SUCCESS(st) ? 0 : (ULONG)st);
    if (!NT_SUCCESS(st))
        return st;

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(Translated, i);
        if (d->Type != CmResourceTypeMemory)
            continue;
        total++;
        if (n < ARRAYSIZE(res)) {
            res[n].Start = (ULONG64)d->u.Memory.Start.QuadPart;
            res[n].Length = d->u.Memory.Length;
            n++;
        }
    }
    st = MtResPick(res, n, &pick);
    MtRecPut(&Dev->Mt->Rec, MT_STEP_RESOURCES, st, pick.Have, total, pick.Unknown, pick.Short);
    if (!NT_SUCCESS(st))
        return st;

    gpu.QuadPart = (LONGLONG)res[pick.Gpu].Start;
    top.QuadPart = (LONGLONG)res[pick.MfgTop].Start;
    Dev->Gpu.Regs = (volatile ULONG *)MmMapIoSpaceEx(gpu, MT_GPU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (Dev->Gpu.Regs == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Dev->Gpu.RegsLength = MT_GPU_SIZE;
    Dev->Gpu.Rec = MtRecHook;
    Dev->Gpu.RecOwner = &Dev->Mt->Rec;
    return MtHostAttach(&Dev->Mt->Host, &Dev->Mt->Rec, top);
}

/* After ReleaseHardware's own work, and after a PrepareHardware that
 * failed: everything MtPrepare took, whatever it got to. */
static void MtRelease(PDEVICE_CONTEXT Dev)
{
    if (Dev->Gpu.Regs != NULL) {
        MmUnmapIoSpace((PVOID)Dev->Gpu.Regs, Dev->Gpu.RegsLength);
        Dev->Gpu.Regs = NULL;
    }
    if (Dev->Mt == NULL)
        return;
    MtHostDetach(&Dev->Mt->Host);
    MtRecPut(&Dev->Mt->Rec, MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);
    Dev->Gpu.Rec = NULL;
    Dev->Gpu.RecOwner = NULL;
    MtRecClose(&Dev->Mt->Rec);
    ExFreePoolWithTag(Dev->Mt, MK_MT_TAG);
    Dev->Mt = NULL;
}

/* The shader cores, tiler and L2 down, then the power domains, clocks and
 * rails. Only with the GPU marked not ready under Lock, so no MMU flush is
 * left touching its registers. */
static void MtDown(PDEVICE_CONTEXT Dev)
{
    if (!Dev->Gpu.Powered)
        return;
    (void)MkGpuCoresOff(&Dev->Gpu);
    Dev->Gpu.Powered = FALSE;
    (void)MtHostPowerOff(&Dev->Mt->Host);
}
#endif

NTSTATUS MkEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    NTSTATUS st;

#ifdef MALI_SOC_MT6789
    st = MtPrepare(Device, dev, Translated);
    if (!NT_SUCCESS(st)) {
        MtRelease(dev);
        return st;
    }
#endif
    for (ULONG i = 0; i < WdfCmResourceListGetCount(Translated); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(Translated, i);
        if (d->Type == CmResourceTypeMemory) {
#ifdef MALI_SOC_RK3576
            /* The first memory resource must match the GPU's SoC row. */
            if (dev->Gpu.Regs == NULL) {
                if (!MkSocGpuRegsOk(dev->Gpu.Soc, (ULONG64)d->u.Memory.Start.QuadPart, d->u.Memory.Length)) {
                    MkLog(dev, L"SocGpuPaMismatch", d->u.Memory.Start.LowPart);
                    MkSocLogRefusal(WdfDeviceWdmGetDeviceObject(Device), STATUS_DEVICE_CONFIGURATION_ERROR,
                                    L"malikm: GPU0's register block does not match its SoC");
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                dev->Gpu.RegsLength = d->u.Memory.Length;
                dev->Gpu.Regs = (volatile ULONG *)MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length,
                                                            PAGE_READWRITE | PAGE_NOCACHE);
            }
#endif
        } else if (d->Type == CmResourceTypeInterrupt && dev->InterruptCount < 3) {
            WDF_INTERRUPT_CONFIG cfg;
            WDF_INTERRUPT_CONFIG_INIT(&cfg, MkEvtIsr, MkEvtDpc);
            cfg.InterruptRaw = WdfCmResourceListGetDescriptor(Raw, i);
            cfg.InterruptTranslated = d;
            st = WdfInterruptCreate(Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES,
                                    &dev->Interrupts[dev->InterruptCount]);
            if (!NT_SUCCESS(st))
                return st;
            dev->InterruptCount++;
        }
    }
    if (dev->Gpu.Regs == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    MkLog(dev, L"Interrupts", dev->InterruptCount);
    return MkMmuInit(&dev->Gpu);
}

NTSTATUS MkEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    UNREFERENCED_PARAMETER(Translated);

    /* Every file has been cleaned up by now; free what jobs still held. */
    ExAcquireFastMutex(&dev->Lock);
    MkReapZombies(dev);
    ExReleaseFastMutex(&dev->Lock);
    MkMmuFree(&dev->Gpu);
#ifdef MALI_SOC_MT6789
    MtRelease(dev);
#elif defined(MALI_SOC_RK3576)
    if (dev->Gpu.Regs != NULL) {
        MmUnmapIoSpace((PVOID)dev->Gpu.Regs, dev->Gpu.RegsLength);
        dev->Gpu.Regs = NULL;
    }
#endif
    return STATUS_SUCCESS;
}

/* Interrupts are connected after this returns and disconnected before D0Exit
 * runs, so the ISR only ever sees a powered GPU. On the MT6789 the GPU is
 * powered here and off again in D0Exit; a D0Entry that fails leaves it off
 * (D0Exit does not follow a failed D0Entry). */
NTSTATUS MkEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    NTSTATUS st;
    UNREFERENCED_PARAMETER(PreviousState);

#ifdef MALI_SOC_MT6789
    MtRecPut(&dev->Mt->Rec, MT_STEP_DSTATE, STATUS_SUCCESS, (ULONG)PreviousState, (ULONG)WdfPowerDeviceD0, 0, 0);
    st = MtHostPowerOn(&dev->Mt->Host);
    if (!NT_SUCCESS(st))
        return st;
    dev->Gpu.Powered = TRUE;
#endif
    st = MkGpuInit(&dev->Gpu);
    if (NT_SUCCESS(st)) {
        st = MkWorkerStart(dev);
        if (!NT_SUCCESS(st))
            MkGpuStop(&dev->Gpu);
    }
    if (!NT_SUCCESS(st)) {
        MkLog(dev, L"InitStatus", (ULONG)st);
#ifdef MALI_SOC_MT6789
        MtDown(dev);
#endif
    }
#ifdef MALI_SOC_MT6789
    MtRecPut(&dev->Mt->Rec, MT_STEP_START_DONE, st, dev->Gpu.Ready, dev->InterruptCount, dev->Gpu.Powered, 0);
#endif
    return st;
}

NTSTATUS MkEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    MkWorkerStop(dev);
    /* Under Lock: an MMU flush runs under it and only while the GPU is ready. */
    ExAcquireFastMutex(&dev->Lock);
    MkGpuStop(&dev->Gpu);
    ExReleaseFastMutex(&dev->Lock);
#ifdef MALI_SOC_MT6789
    MtRecPut(&dev->Mt->Rec, MT_STEP_DSTATE, STATUS_SUCCESS, (ULONG)WdfPowerDeviceD0, (ULONG)TargetState, 0, 0);
    MtDown(dev);
#endif
    return STATUS_SUCCESS;
}

VOID MkEvtFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject)
{
    PFILE_CONTEXT f = GetFileContext(FileObject);
    UNREFERENCED_PARAMETER(Device);

    RtlZeroMemory(f, sizeof(*f));
    InitializeListHead(&f->Mappings);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

VOID MkEvtFileCleanup(WDFFILEOBJECT FileObject)
{
    MkFileCleanup(GetDeviceContext(WdfFileObjectGetDevice(FileObject)), GetFileContext(FileObject));
}

/* Every request is handled here, synchronously, in the thread that sent it:
 * user mappings have to be made in the calling process, and waits may block. */
VOID MkEvtIoInCallerContext(WDFDEVICE Device, WDFREQUEST Request)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    WDF_REQUEST_PARAMETERS params;
    WDFFILEOBJECT fo = WdfRequestGetFileObject(Request);
    PVOID buf = NULL;
    size_t len = 0, outLen;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type != WdfRequestTypeDeviceControl || fo == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    outLen = params.Parameters.DeviceIoControl.OutputBufferLength;
    /* METHOD_BUFFERED: input and output share one system buffer. */
    st = WdfRequestRetrieveInputBuffer(Request, 1, &buf, &len);
    if (!NT_SUCCESS(st)) {
        WdfRequestComplete(Request, st);
        return;
    }
    PFILE_CONTEXT file = GetFileContext(fo);

    switch (params.Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_MALIKM_DRM: {
        MALIKM_DRM_HEADER *h = (MALIKM_DRM_HEADER *)buf;
        if (len < sizeof(*h) || h->Size > len - sizeof(*h) || outLen < sizeof(*h) + h->Size) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        h->Result = MkDrmIoctl(dev, file, h->Nr, (PUCHAR)(h + 1), len - sizeof(*h));
        info = sizeof(*h) + h->Size;
        break;
    }
    case IOCTL_MALIKM_MAP: {
        MALIKM_DRM_HEADER *h = (MALIKM_DRM_HEADER *)buf;
        if (len < sizeof(*h) + sizeof(MALIKM_MAP) || outLen < len) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        h->Result = MkMap(dev, file, (MALIKM_MAP *)(h + 1));
        info = sizeof(*h) + sizeof(MALIKM_MAP);
        break;
    }
    case IOCTL_MALIKM_UNMAP: {
        MALIKM_DRM_HEADER *h = (MALIKM_DRM_HEADER *)buf;
        if (len < sizeof(*h) + sizeof(MALIKM_UNMAP) || outLen < sizeof(*h)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        h->Result = MkUnmap(dev, file, (PVOID)(ULONG_PTR)((MALIKM_UNMAP *)(h + 1))->Address);
        info = sizeof(*h);
        break;
    }
    case IOCTL_MALIKM_VERSION: {
        MALIKM_VERSION *v = (MALIKM_VERSION *)buf;
        if (len < sizeof(*v) || outLen < sizeof(*v)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlZeroMemory(v, sizeof(*v));
        v->Major = MALIKM_DRM_MAJOR;
        v->Minor = MALIKM_DRM_MINOR;
        RtlCopyMemory(v->Name, "panfrost", 9);
        info = sizeof(*v);
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    WdfRequestCompleteWithInformation(Request, st, NT_SUCCESS(st) ? info : 0);
}

NTSTATUS MkEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES attr, fileAttr;
    DECLARE_CONST_UNICODE_STRING(name, MALIKM_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(link, MALIKM_DOS_NAME);
    /* SYSTEM and administrators: all; everyone else: read and write. The
     * D3D application opening the device is an ordinary user process. */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;WD)");
    WDFDEVICE device;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = MkEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = MkEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = MkEvtD0Entry;
    pnp.EvtDeviceD0Exit = MkEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, MkEvtFileCreate, WDF_NO_EVENT_CALLBACK, MkEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttr, FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, &fileAttr);
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, MkEvtIoInCallerContext);

    st = WdfDeviceInitAssignName(DeviceInit, &name);
    if (!NT_SUCCESS(st))
        return st;
    st = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(st))
        return st;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    st = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;

    PDEVICE_CONTEXT dev = GetDeviceContext(device);
    dev->Device = device;
    dev->Gpu.Log = MkLogHook;
    dev->Gpu.LogOwner = dev;
#ifdef MALI_SOC_RK3576
    dev->Gpu.Soc = MkSocFromPdo(WdfDeviceWdmGetPhysicalDevice(device));
    MkLog(dev, L"Soc", dev->Gpu.Soc != NULL ? dev->Gpu.Soc->Id : 0);
    if (dev->Gpu.Soc == NULL) {
        MkSocLogRefusal(WdfDeviceWdmGetDeviceObject(device), STATUS_NOT_SUPPORTED,
                        L"malikm: GPU0's hardware ID is not RKCP7402 or RKCP6402");
        return STATUS_NOT_SUPPORTED;
    }
#endif
    ExInitializeFastMutex(&dev->Lock);
    KeInitializeSpinLock(&dev->QueueLock);
    InitializeListHead(&dev->Queue);
    InitializeListHead(&dev->Zombies);
    KeInitializeEvent(&dev->QueueEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev->JobIrqEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev->ProgressEvent, NotificationEvent, FALSE);

    return WdfDeviceCreateSymbolicLink(device, &link);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

#ifdef MALI_SOC_MT6789
    RtlInitEmptyUnicodeString(&MkParamsPath, MkParamsBuf, sizeof(MkParamsBuf));
    if (RegistryPath == NULL || !NT_SUCCESS(RtlAppendUnicodeStringToString(&MkParamsPath, RegistryPath)) ||
        !NT_SUCCESS(RtlAppendUnicodeToString(&MkParamsPath, L"\\Parameters")))
        MkParamsPath.Length = 0;
#endif
    WDF_DRIVER_CONFIG_INIT(&config, MkEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
