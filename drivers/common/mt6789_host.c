// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789's Windows side (mt6789.h): the durable record in the registry,
 * and the GPU's power through the SoC power driver.
 *
 * The SoC power driver (Mu-Silicium MtkSpm, ACPI SPM0, which GPU0 depends
 * on) owns SPM, INFRACFG_AO, TOPCKGEN, APMIXEDSYS and the PMIC. It
 * publishes the MFG power interface (MfgPowerInterface.h) on its device:
 * found here by the device interface, opened while the lease is held (so
 * SPM0 is not removed under it) and queried with IRP_MN_QUERY_INTERFACE,
 * as Mu-Silicium's MtkConn finds the same driver's CONN interface. The
 * lease is taken once per start and entered around each power sequence.
 */
#include "mt6789.h"

#define MT_TAG                  '97tM'

/* ---- the record ---- */

static void RecFlush(MT_REC *R, BOOLEAN Hard)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(MT_REC_VALUE);
    HANDLE key;
    LONG next;

    (void)KeWaitForSingleObject(&R->Lock, Executive, KernelMode, FALSE, NULL);
    next = ((MT_REC_HEADER *)R->Buf)->Next;
    RtlCopyMemory(R->Copy, R->Buf, MT_REC_BYTES);
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(R->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &key))) {
        (void)ZwSetValueKey(key, &name, 0, REG_BINARY, R->Copy, MT_REC_BYTES);
        if (Hard)
            (void)ZwFlushKey(key);
        ZwClose(key);
    }
    InterlockedExchange(&R->Flushed, next);
    KeReleaseMutex(&R->Lock, FALSE);
}

static IO_WORKITEM_ROUTINE_EX RecWork;

static void RecQueue(MT_REC *R)
{
    if (R->Item != NULL && InterlockedCompareExchange(&R->Queued, 1, 0) == 0)
        IoQueueWorkItemEx(R->Item, RecWork, DelayedWorkQueue, R);
}

static VOID RecWork(PVOID IoObject, PVOID Context, PIO_WORKITEM Item)
{
    MT_REC *r = (MT_REC *)Context;
    UNREFERENCED_PARAMETER(IoObject);
    UNREFERENCED_PARAMETER(Item);

    /* Hard: what comes from above PASSIVE_LEVEL is a job's result or a
     * GPU reset, the entries worth having after a hang. */
    RecFlush(r, TRUE);
    InterlockedExchange(&r->Queued, 0);
    if (((MT_REC_HEADER *)r->Buf)->Next != r->Flushed)
        RecQueue(r);
}

void MtRecOpen(MT_REC *R, PDEVICE_OBJECT Pdo, PVOID IoObject, UCHAR Writer)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(MT_REC_VALUE);
    const ULONG infoSize = (ULONG)FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + MT_REC_BYTES;
    PKEY_VALUE_PARTIAL_INFORMATION info;
    ULONG got = 0, len;
    HANDLE key;

    RtlZeroMemory(R, sizeof(*R));
    R->Pdo = Pdo;
    R->Writer = Writer;
    KeInitializeMutex(&R->Lock, 0);
    R->Buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, MT_REC_BYTES, MT_TAG);
    R->Copy = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, MT_REC_BYTES, MT_TAG);
    R->Item = (PIO_WORKITEM)ExAllocatePool2(POOL_FLAG_NON_PAGED, IoSizeofWorkItem(), MT_TAG);
    info = (PKEY_VALUE_PARTIAL_INFORMATION)ExAllocatePool2(POOL_FLAG_PAGED, infoSize, MT_TAG);
    if (R->Buf == NULL || R->Copy == NULL || R->Item == NULL || info == NULL) {
        if (R->Buf != NULL)
            ExFreePoolWithTag(R->Buf, MT_TAG);
        if (R->Copy != NULL)
            ExFreePoolWithTag(R->Copy, MT_TAG);
        if (R->Item != NULL)
            ExFreePoolWithTag(R->Item, MT_TAG);
        if (info != NULL)
            ExFreePoolWithTag(info, MT_TAG);
        R->Buf = R->Copy = NULL;
        R->Item = NULL;
        return;
    }
    IoInitializeWorkItem(IoObject, R->Item);
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &key))) {
        if (NT_SUCCESS(ZwQueryValueKey(key, &name, KeyValuePartialInformation, info, infoSize, &len)) &&
            info->Type == REG_BINARY && info->DataLength == MT_REC_BYTES) {
            RtlCopyMemory(R->Buf, info->Data, MT_REC_BYTES);
            got = MT_REC_BYTES;
        }
        ZwClose(key);
    }
    ExFreePoolWithTag(info, MT_TAG);
    MtRecAdopt(R->Buf, got);
    /* Before this start appends anything: what the last one left. */
    MtGuardScan(R->Buf, &R->Guard);
}

void MtRecPut(MT_REC *R, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D)
{
    KIRQL irql = KeGetCurrentIrql();

    if (R == NULL || R->Buf == NULL)
        return;
    (void)MtRecAppend(R->Buf, R->Writer, Step, Status, (ULONG)(KeQueryInterruptTime() / 10000), A, B, C, D);
    if (irql == PASSIVE_LEVEL)
        RecFlush(R, MtRecHard(Step, Status));
    else if (irql <= DISPATCH_LEVEL)
        RecQueue(R);
    else
        InterlockedExchange(&R->Pending, 1);
}

void MtRecHook(void *Owner, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MtRecPut((MT_REC *)Owner, Step, Status, A, B, C, D);
}

void MtRecKick(MT_REC *R)
{
    if (R != NULL && R->Buf != NULL && InterlockedExchange(&R->Pending, 0) != 0)
        RecQueue(R);
}

void MtRecClose(MT_REC *R)
{
    if (R->Buf == NULL)
        return;
    /* The work item only writes the registry: it ends. */
    while (InterlockedCompareExchange(&R->Queued, 0, 0) != 0) {
        LARGE_INTEGER d;
        d.QuadPart = -10LL * 10000;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
    RecFlush(R, TRUE);
    IoUninitializeWorkItem(R->Item);
    ExFreePoolWithTag(R->Item, MT_TAG);
    ExFreePoolWithTag(R->Copy, MT_TAG);
    ExFreePoolWithTag(R->Buf, MT_TAG);
    R->Item = NULL;
    R->Buf = R->Copy = NULL;
}

/* ---- the start guard ---- */

/* A REG_DWORD of the key; FALSE when it is not there or not a DWORD. */
static BOOLEAN DwordRead(HANDLE Key, PCWSTR Name, ULONG *Value)
{
    UNICODE_STRING name;
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; ULONG Pad; } v;
    ULONG len;

    RtlInitUnicodeString(&name, Name);
    if (!NT_SUCCESS(ZwQueryValueKey(Key, &name, KeyValuePartialInformation, &v, sizeof(v), &len)) ||
        v.Info.Type != REG_DWORD || v.Info.DataLength != sizeof(ULONG))
        return FALSE;
    *Value = *(ULONG UNALIGNED *)v.Info.Data;
    return TRUE;
}

static BOOLEAN GuardRead(void *Ctx, ULONG *Value)
{
    return DwordRead((HANDLE)Ctx, MT_GUARD_VALUE, Value);
}

static NTSTATUS GuardClear(void *Ctx)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(MT_GUARD_VALUE);
    NTSTATUS st = ZwDeleteValueKey((HANDLE)Ctx, &name);

    if (NT_SUCCESS(st))
        st = ZwFlushKey((HANDLE)Ctx);
    return st;
}

static BOOLEAN ProbRead(void *Ctx, ULONG *Limit, ULONG *Boots)
{
    if (!DwordRead((HANDLE)Ctx, MT_PROBATION_VALUE, Limit))
        return FALSE;
    if (!DwordRead((HANDLE)Ctx, MT_PROBATION_BOOTS, Boots))
        *Boots = 0;
    return TRUE;
}

static NTSTATUS ProbWrite(void *Ctx, ULONG Boots)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(MT_PROBATION_BOOTS);
    NTSTATUS st = ZwSetValueKey((HANDLE)Ctx, &name, 0, REG_DWORD, &Boots, sizeof(Boots));

    if (NT_SUCCESS(st))
        st = ZwFlushKey((HANDLE)Ctx);
    return st;
}

NTSTATUS MtGuardStart(MT_REC *R, PUNICODE_STRING Params)
{
    MT_GUARD_IO io;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;
    NTSTATUS st;

    if (R == NULL)
        return STATUS_SUCCESS;
    if (Params != NULL && Params->Length != 0) {
        InitializeObjectAttributes(&oa, Params, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (!NT_SUCCESS(ZwOpenKey(&key, KEY_READ | KEY_WRITE, &oa)))
            key = NULL;
    }
    io.Ctx = key;
    io.Read = GuardRead;
    io.Clear = GuardClear;
    io.ProbRead = ProbRead;
    io.ProbWrite = ProbWrite;
    if (R->Buf != NULL) {
        st = MtGuardRun(&R->Guard, key != NULL ? &io : NULL, MtRecHook, R);
    } else {
        /* Without memory for the record nothing was read: the guard has
         * nothing to go by, and the override is left alone. The
         * probation counts all the same. */
        MT_PROBATION p;

        MtProbationCount(key != NULL ? &io : NULL, &p);
        st = MtProbationRefuses(&p) ? MT_GUARD_STATUS : STATUS_SUCCESS;
    }
    if (key != NULL)
        ZwClose(key);
    return st;
}

/* ---- the MFG power lease ---- */

static void HRec(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MtRecPut(((MT_HOST *)Ctx)->Rec, Step, Status, A, B, C, D);
}

static NTSTATUS HRd(void *Ctx, ULONG Region, ULONG Off, ULONG *Value)
{
    MT_HOST *h = (MT_HOST *)Ctx;

    if (Region == MT_R_MFGTOP) {
        if (h->MfgTop == NULL || Off >= MT_MFGTOP_SIZE || (Off & 3) != 0)
            return STATUS_INVALID_PARAMETER;
        *Value = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)h->MfgTop + Off));
        return STATUS_SUCCESS;
    }
    if (Region > MT_R_APMIXED)
        return STATUS_INVALID_PARAMETER;
    return h->Spm.Read32(h->Spm.Header.Context, h->Token, (MTK_MFG_POWER_REGION)Region, Off, Value);
}

static NTSTATUS HWr(void *Ctx, ULONG Region, ULONG Off, ULONG Value)
{
    MT_HOST *h = (MT_HOST *)Ctx;

    if (Region == MT_R_MFGTOP) {
        if (h->MfgTop == NULL || Off >= MT_MFGTOP_SIZE || (Off & 3) != 0)
            return STATUS_INVALID_PARAMETER;
        WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)h->MfgTop + Off), Value);
#if defined(_M_ARM64)
        __dsb(_ARM64_BARRIER_SY);   /* reached the block before the next step */
#else
        KeMemoryBarrier();
#endif
        return STATUS_SUCCESS;
    }
    if (Region > MT_R_APMIXED)
        return STATUS_INVALID_PARAMETER;
    return h->Spm.Write32(h->Spm.Header.Context, h->Token, (MTK_MFG_POWER_REGION)Region, Off, Value);
}

static NTSTATUS HPmicRd(void *Ctx, ULONG Addr, USHORT *Value)
{
    MT_HOST *h = (MT_HOST *)Ctx;
    return h->Spm.PmicRead16(h->Spm.Header.Context, h->Token, Addr, Value);
}

static NTSTATUS HPmicWr(void *Ctx, ULONG Addr, USHORT Value)
{
    MT_HOST *h = (MT_HOST *)Ctx;
    return h->Spm.PmicWrite16(h->Spm.Header.Context, h->Token, Addr, Value);
}

static void HDelay(void *Ctx, ULONG Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Us);
}

static NTSTATUS QueryInterface(PDEVICE_OBJECT Top, MTK_MFG_POWER_INTERFACE *If)
{
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    PIO_STACK_LOCATION sp;
    PIRP irp;
    NTSTATUS st;

    RtlZeroMemory(If, sizeof(*If));
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, Top, NULL, 0, NULL, &done, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &GUID_MTK_MFG_POWER_INTERFACE_V1;
    sp->Parameters.QueryInterface.Size = sizeof(*If);
    sp->Parameters.QueryInterface.Version = MTK_MFG_POWER_INTERFACE_VERSION;
    sp->Parameters.QueryInterface.Interface = (PINTERFACE)If;
    sp->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    st = IoCallDriver(Top, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (!NT_SUCCESS(st))
        return st;
    if (If->Header.Size < sizeof(*If) || If->Header.Version != MTK_MFG_POWER_INTERFACE_VERSION ||
        If->Acquire == NULL || If->Enter == NULL || If->Read32 == NULL || If->Write32 == NULL ||
        If->PmicRead16 == NULL || If->PmicWrite16 == NULL || If->Leave == NULL || If->Release == NULL) {
        if (If->Header.InterfaceDereference != NULL)
            If->Header.InterfaceDereference(If->Header.Context);
        RtlZeroMemory(If, sizeof(*If));
        return STATUS_NOINTERFACE;
    }
    return STATUS_SUCCESS;
}

/* SPM0 by its device interface: exactly one. */
static NTSTATUS SpmOpen(MT_HOST *H)
{
    PWSTR list = NULL, p;
    ULONG paths = 0;
    UNICODE_STRING name;
    PDEVICE_OBJECT dev = NULL, top;
    NTSTATUS st;

    st = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MFG_POWER, NULL, 0, &list);
    if (NT_SUCCESS(st) && list != NULL)
        for (p = list; *p != L'\0'; p += wcslen(p) + 1)
            paths++;
    if (NT_SUCCESS(st) && paths != 1)
        st = paths == 0 ? STATUS_DEVICE_NOT_CONNECTED : STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&name, list);
        st = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &H->SpmFile, &dev);
    }
    if (list != NULL)
        ExFreePool(list);
    MtRecPut(H->Rec, MT_STEP_SPM_FIND, st, paths, 0, 0, 0);
    if (!NT_SUCCESS(st)) {
        H->SpmFile = NULL;
        return st;
    }
    top = IoGetAttachedDeviceReference(dev);
    st = QueryInterface(top, &H->Spm);
    ObDereferenceObject(top);
    MtRecPut(H->Rec, MT_STEP_SPM_QUERY, st, H->Spm.Header.Size, H->Spm.Header.Version, 0, 0);
    if (!NT_SUCCESS(st)) {
        ObDereferenceObject(H->SpmFile);
        H->SpmFile = NULL;
        return st;
    }
    H->SpmHave = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS MtHostAttach(MT_HOST *H, MT_REC *Rec, PHYSICAL_ADDRESS MfgTop)
{
    NTSTATUS st;

    RtlZeroMemory(H, sizeof(*H));
    H->Rec = Rec;
    H->Power.Io.Ctx = H;
    H->Power.Io.Rd = HRd;
    H->Power.Io.Wr = HWr;
    H->Power.Io.PmicRd = HPmicRd;
    H->Power.Io.PmicWr = HPmicWr;
    H->Power.Io.DelayUs = HDelay;
    H->Power.Io.Rec = HRec;

    H->MfgTop = (volatile ULONG *)MmMapIoSpaceEx(MfgTop, MT_MFGTOP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    st = H->MfgTop != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    MtRecPut(Rec, MT_STEP_MFGTOP_MAP, st, (ULONG)MfgTop.QuadPart, (ULONG)(MfgTop.QuadPart >> 32), 0, 0);
    if (NT_SUCCESS(st))
        st = SpmOpen(H);
    if (NT_SUCCESS(st)) {
        st = H->Spm.Acquire(H->Spm.Header.Context, &H->Token);
        MtRecPut(Rec, MT_STEP_SPM_ACQUIRE, st, 0, 0, 0, 0);
        H->Leased = NT_SUCCESS(st);
    }
    if (!NT_SUCCESS(st))
        MtHostDetach(H);
    return st;
}

void MtHostDetach(MT_HOST *H)
{
    if (H->Leased && H->Power.On)
        (void)MtHostPowerOff(H);
    if (H->Leased && !H->Poisoned) {
        /* Refused while the lease is entered or poisoned: then the token
         * stays with the provider until SPM0 restarts. */
        NTSTATUS st = H->Spm.Release(H->Spm.Header.Context, H->Token);
        MtRecPut(H->Rec, MT_STEP_SPM_RELEASE, st, 0, 0, 0, 0);
    } else if (H->Leased) {
        MtRecPut(H->Rec, MT_STEP_SPM_RELEASE, STATUS_DEVICE_BUSY, 1, 0, 0, 0);
    }
    H->Leased = FALSE;
    H->Token = 0;
    if (H->SpmHave) {
        H->Spm.Header.InterfaceDereference(H->Spm.Header.Context);
        H->SpmHave = FALSE;
    }
    if (H->SpmFile != NULL) {
        ObDereferenceObject(H->SpmFile);
        H->SpmFile = NULL;
    }
    if (H->MfgTop != NULL) {
        MmUnmapIoSpace((PVOID)H->MfgTop, MT_MFGTOP_SIZE);
        H->MfgTop = NULL;
    }
}

static NTSTATUS Run(MT_HOST *H, BOOLEAN On)
{
    NTSTATUS st;

    if (!H->Leased || H->Poisoned) {
        MtRecPut(H->Rec, MT_STEP_SPM_ENTER, STATUS_DEVICE_NOT_READY, H->Leased, H->Poisoned, 0, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    st = H->Spm.Enter(H->Spm.Header.Context, H->Token);
    MtRecPut(H->Rec, MT_STEP_SPM_ENTER, st, On, 0, 0, 0);
    if (!NT_SUCCESS(st))
        return st;
    st = On ? MtPowerOn(&H->Power) : MtPowerOff(&H->Power);
    /* Uncertain: something may still be on that this driver could not
     * take down safely; the regions go to nobody else until SPM0 restarts. */
    H->Spm.Leave(H->Spm.Header.Context, H->Token, H->Power.Uncertain);
    if (H->Power.Uncertain)
        H->Poisoned = TRUE;
    MtRecPut(H->Rec, MT_STEP_SPM_LEAVE, st, H->Power.Uncertain, H->Power.FailStep, H->Power.Hz, On);
    return st;
}

NTSTATUS MtHostPowerOn(MT_HOST *H)
{
    return Run(H, TRUE);
}

NTSTATUS MtHostPowerOff(MT_HOST *H)
{
    return Run(H, FALSE);
}
