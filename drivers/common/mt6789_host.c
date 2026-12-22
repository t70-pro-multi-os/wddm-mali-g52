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
 * lease is taken once per start and entered around each power sequence
 * and each change of the operating point.
 *
 * DVFS (maliwddm): a high-resolution timer samples the GPU's busy time
 * every MT_GOV_PERIOD_US at DISPATCH_LEVEL and runs the governor
 * (MtDvfsTick); a row it asks for is changed by the worker thread at
 * PASSIVE_LEVEL inside the lease. The timer stops while the GPU is off,
 * and at idle once the GPU is at the slowest row; work queued for the GPU
 * starts it again (MtHostDvfsWake).
 */
#include "mt6789.h"

#define MT_TAG                  '97tM'

/* ---- the record ---- */

static LONG RecNext(const MT_REC *R)
{
    return ((const MT_REC_HEADER *)R->Buf)->Next;
}

/* The ring to the registry, and on to the disk if an entry in it asked for
 * that. FALSE, and nothing written, inside another thread's sequence, also
 * one that began or ended while the ring was copied: its end writes. */
static BOOLEAN RecFlush(MT_REC *R)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(MT_REC_VALUE);
    LONG held, next, due;
    BOOLEAN whole;
    HANDLE key;

    (void)KeWaitForSingleObject(&R->Lock, Executive, KernelMode, FALSE, NULL);
    held = InterlockedCompareExchange(&R->Held, 0, 0);
    due = InterlockedExchange(&R->Due, 0);
    next = RecNext(R);
    RtlCopyMemory(R->Copy, R->Buf, MT_REC_BYTES);
    whole = InterlockedCompareExchange(&R->Held, 0, 0) == held &&
            ((held & 1) == 0 || R->Holder == KeGetCurrentThread());
    if (!whole) {
        if (due)
            InterlockedExchange(&R->Due, 1);
    } else {
        if (NT_SUCCESS(IoOpenDeviceRegistryKey(R->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &key))) {
            (void)ZwSetValueKey(key, &name, 0, REG_BINARY, R->Copy, MT_REC_BYTES);
            if (due)
                (void)ZwFlushKey(key);
            ZwClose(key);
        }
        InterlockedExchange(&R->Flushed, next);
    }
    KeReleaseMutex(&R->Lock, FALSE);
    return whole;
}

static IO_WORKITEM_ROUTINE_EX RecWork;

static void RecQueue(MT_REC *R)
{
    if (InterlockedCompareExchange(&R->Queued, 1, 0) != 0)
        return;
    if (ExAcquireRundownProtection(&R->Work))
        IoQueueWorkItemEx(R->Item, RecWork, DelayedWorkQueue, R);
    else
        InterlockedExchange(&R->Queued, 0);     /* MtRecClose writes what is left */
}

static VOID RecWork(PVOID IoObject, PVOID Context, PIO_WORKITEM Item)
{
    MT_REC *r = (MT_REC *)Context;
    BOOLEAN wrote;
    UNREFERENCED_PARAMETER(IoObject);
    UNREFERENCED_PARAMETER(Item);

    wrote = RecFlush(r);
    InterlockedExchange(&r->Queued, 0);
    /* Again for what came meanwhile: after a write anything new, else once
     * the sequence is over (if it is not, MtRecEnd finds Queued clear). */
    if (wrote ? RecNext(r) != r->Flushed : (InterlockedCompareExchange(&r->Held, 0, 0) & 1) == 0)
        RecQueue(r);
    /* Last: MtRecClose frees r once nobody holds this. */
    ExReleaseRundownProtection(&r->Work);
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
    ExInitializeRundownProtection(&R->Work);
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
    /* At PASSIVE_LEVEL only: a DPC or an interrupt that runs on top of the
     * quiet thread is not its work. */
    if (R->Quiet != NULL && irql == PASSIVE_LEVEL && (NT_SUCCESS(Status) || R->Mute) &&
        R->Quiet == KeGetCurrentThread()) {
        InterlockedIncrement(&R->Quieted);
        return;
    }
    (void)MtRecAppend(R->Buf, R->Writer, Step, Status, (ULONG)(KeQueryInterruptTime() / 10000), A, B, C, D);
    /* What comes from above PASSIVE_LEVEL is a job's result or a GPU reset,
     * worth having after a hang. */
    if (irql != PASSIVE_LEVEL || MtRecHard(Step, Status))
        InterlockedExchange(&R->Due, 1);
    if (irql > DISPATCH_LEVEL)
        InterlockedExchange(&R->Pending, 1);
    else if (irql != PASSIVE_LEVEL)
        RecQueue(R);
    else if (R->Holder == KeGetCurrentThread())
        return;                 /* MtRecEnd's */
    else if (!R->Lazy)
        (void)RecFlush(R);
    else if ((Step & MT_STEP_BEGIN) == 0)
        RecQueue(R);
}

BOOLEAN MtRecBegin(MT_REC *R, ULONG Step, BOOLEAN Wait, ULONG A, ULONG B)
{
    BOOLEAN hold;

    if (R == NULL || R->Buf == NULL)
        return FALSE;
    hold = R->Holder != KeGetCurrentThread() && (R->Lazy || !R->Trial);
    if (hold) {
        R->Holder = KeGetCurrentThread();
        InterlockedIncrement(&R->Held);
    }
    MtRecPut(R, Step | MT_STEP_BEGIN, STATUS_PENDING, A, B, 0, 0);
    if (hold && (Wait || !R->Lazy))
        (void)RecFlush(R);
    return hold;
}

void MtRecEnd(MT_REC *R)
{
    R->Holder = NULL;
    InterlockedIncrement(&R->Held);
    if (RecNext(R) == R->Flushed)
        return;
    if (R->Lazy)
        RecQueue(R);
    else
        (void)RecFlush(R);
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
    /* No work item is queued after this, and the last has let go of R. */
    ExWaitForRundownProtectionRelease(&R->Work);
    InterlockedExchange(&R->Due, 1);
    (void)RecFlush(R);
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

static BOOLEAN ProbRead(void *Ctx, ULONG *Limit, ULONG *Boots, ULONG *Build)
{
    if (!DwordRead((HANDLE)Ctx, MT_PROBATION_VALUE, Limit))
        return FALSE;
    if (!DwordRead((HANDLE)Ctx, MT_PROBATION_BOOTS, Boots))
        *Boots = 0;
    if (!DwordRead((HANDLE)Ctx, MT_PROBATION_BUILD, Build))
        *Build = 0;
    return TRUE;
}

static NTSTATUS ProbWrite(void *Ctx, ULONG Boots, ULONG Build)
{
    UNICODE_STRING boots = RTL_CONSTANT_STRING(MT_PROBATION_BOOTS), build = RTL_CONSTANT_STRING(MT_PROBATION_BUILD);
    NTSTATUS st = ZwSetValueKey((HANDLE)Ctx, &boots, 0, REG_DWORD, &Boots, sizeof(Boots));

    if (NT_SUCCESS(st))
        st = ZwSetValueKey((HANDLE)Ctx, &build, 0, REG_DWORD, &Build, sizeof(Build));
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
        st = MtGuardRun(&R->Guard, R->Build, key != NULL ? &io : NULL, MtRecHook, R, &R->Trial);
    } else {
        /* Without memory for the record nothing was read: the guard has
         * nothing to go by, and the override is left alone. The
         * probation counts all the same. */
        MT_PROBATION p;

        MtProbationCount(key != NULL ? &io : NULL, R->Build, &p);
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

/* At least Us. The rails' enable times, 200 and 240 us and only when a rail
 * really goes on, as a wait: a stall holds the processor and is for less
 * than 50 us (Microsoft Learn, KeStallExecutionProcessor). The 100 us and
 * less of the domains and clocks stay one: they are in every F0, and a wait
 * ends on a clock tick, up to 15.6 ms away. */
static void HDelay(void *Ctx, ULONG Us)
{
    ULONG64 qpc, now, end = KeQueryInterruptTimePrecise(&qpc) + Us * 10ull;
    LARGE_INTEGER t;
    UNREFERENCED_PARAMETER(Ctx);

    if (Us < 200) {
        KeStallExecutionProcessor(Us);
        return;
    }
    while ((now = KeQueryInterruptTimePrecise(&qpc)) < end) {
        t.QuadPart = -(LONGLONG)(end - now);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

static NTSTATUS HHop(void *Ctx, ULONG Pcw)
{
    MT_HOST *h = (MT_HOST *)Ctx;
    return h->SpmHop(h->Spm.Header.Context, h->Token, Pcw);
}

static NTSTATUS QueryOne(PDEVICE_OBJECT Top, const GUID *Type, USHORT Version, USHORT Size, PINTERFACE If)
{
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    PIO_STACK_LOCATION sp;
    PIRP irp;
    NTSTATUS st;

    RtlZeroMemory(If, Size);
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, Top, NULL, 0, NULL, &done, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = Type;
    sp->Parameters.QueryInterface.Size = Size;
    sp->Parameters.QueryInterface.Version = Version;
    sp->Parameters.QueryInterface.Interface = If;
    sp->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    st = IoCallDriver(Top, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    return st;
}

static BOOLEAN V1Complete(const MTK_MFG_POWER_INTERFACE *If)
{
    return If->Acquire != NULL && If->Enter != NULL && If->Read32 != NULL && If->Write32 != NULL &&
           If->PmicRead16 != NULL && If->PmicWrite16 != NULL && If->Leave != NULL && If->Release != NULL;
}

static void Drop(PINTERFACE If)
{
    if (If->InterfaceDereference != NULL)
        If->InterfaceDereference(If->Context);
}

/* Version 2 first, then version 1; an answer that is short, of another
 * version or missing a function is let go. */
static NTSTATUS QueryInterface(PDEVICE_OBJECT Top, MT_HOST *H)
{
    MTK_MFG_POWER_INTERFACE_V2 v2;
    MTK_MFG_POWER_INTERFACE *v1 = &H->Spm;
    NTSTATUS st;

    st = QueryOne(Top, &GUID_MTK_MFG_POWER_INTERFACE_V2, MTK_MFG_POWER_INTERFACE_VERSION_2, sizeof(v2),
                  (PINTERFACE)&v2);
    if (NT_SUCCESS(st)) {
        if (v2.V1.Header.Size >= sizeof(v2) && v2.V1.Header.Version == MTK_MFG_POWER_INTERFACE_VERSION_2 &&
            V1Complete(&v2.V1) && v2.MfgPllHop != NULL) {
            *v1 = v2.V1;
            H->SpmHop = v2.MfgPllHop;
            return STATUS_SUCCESS;
        }
        Drop(&v2.V1.Header);
    }
    H->SpmHop = NULL;
    st = QueryOne(Top, &GUID_MTK_MFG_POWER_INTERFACE_V1, MTK_MFG_POWER_INTERFACE_VERSION, sizeof(*v1),
                  (PINTERFACE)v1);
    if (!NT_SUCCESS(st))
        return st;
    if (v1->Header.Size < sizeof(*v1) || v1->Header.Version != MTK_MFG_POWER_INTERFACE_VERSION || !V1Complete(v1)) {
        Drop(&v1->Header);
        RtlZeroMemory(v1, sizeof(*v1));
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
    st = QueryInterface(top, H);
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
    KeInitializeMutex(&H->Gate, 0);
    H->Want = -1;
    H->Power.Opp = MT_OPP_FIXED;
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
    if (NT_SUCCESS(st) && H->SpmHop != NULL)
        H->Power.Io.Hop = HHop;
    if (NT_SUCCESS(st)) {
        st = H->Spm.Acquire(H->Spm.Header.Context, &H->Token);
        MtRecPut(Rec, MT_STEP_SPM_ACQUIRE, st, 0, 0, 0, 0);
        H->Leased = NT_SUCCESS(st);
    }
    if (!NT_SUCCESS(st))
        MtHostDetach(H);
    return st;
}

static void DvfsStop(MT_HOST *H);

void MtHostDetach(MT_HOST *H)
{
    DvfsStop(H);
    if (H->Leased && (H->Power.On || H->Power.Rails))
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
    H->Power.Io.Hop = NULL;
    H->SpmHop = NULL;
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

static void GateTake(MT_HOST *H)
{
    (void)KeWaitForSingleObject(&H->Gate, Executive, KernelMode, FALSE, NULL);
}

static void GateGive(MT_HOST *H)
{
    KeReleaseMutex(&H->Gate, FALSE);
}

/* What SPM_ENTER's V0 and SPM_LEAVE's V3 say; 2 there is a change of the
 * operating point (DvfsDo). Idle: off with the rails kept. */
enum { RUN_OFF, RUN_ON, RUN_IDLE = 3 };

static NTSTATUS Run(MT_HOST *H, ULONG Op)
{
    BOOLEAN begun;
    NTSTATUS st;

    if (!H->Leased || H->Poisoned) {
        MtRecPut(H->Rec, MT_STEP_SPM_ENTER, STATUS_DEVICE_NOT_READY, Op, 0, H->Leased, H->Poisoned);
        return STATUS_DEVICE_NOT_READY;
    }
    /* Inside the lease every other user of SPM and the PMIC waits: nothing
     * goes to the disk there (MT_REC). */
    begun = MtRecBegin(H->Rec, MT_STEP_SPM_ENTER, FALSE, Op, 0);
    st = H->Spm.Enter(H->Spm.Header.Context, H->Token);
    MtRecPut(H->Rec, MT_STEP_SPM_ENTER, st, Op, 0, H->Leased, H->Poisoned);
    if (NT_SUCCESS(st)) {
        st = Op == RUN_ON ? MtPowerOn(&H->Power) : MtPowerOff(&H->Power, Op == RUN_IDLE);
        /* Uncertain: something may still be on that this driver could not
         * take down safely; the regions go to nobody else until SPM0
         * restarts. */
        H->Spm.Leave(H->Spm.Header.Context, H->Token, H->Power.Uncertain);
        if (H->Power.Uncertain)
            H->Poisoned = TRUE;
        MtRecPut(H->Rec, MT_STEP_SPM_LEAVE, st, H->Power.Uncertain, H->Power.FailStep, H->Power.Hz, Op);
    }
    if (begun)
        MtRecEnd(H->Rec);
    return st;
}

static void DvfsLive(MT_HOST *H);
static void DvfsQuiet(MT_HOST *H);

NTSTATUS MtHostPowerOn(MT_HOST *H)
{
    NTSTATUS st;

    GateTake(H);
    st = Run(H, RUN_ON);
    if (NT_SUCCESS(st))
        DvfsLive(H);
    GateGive(H);
    return st;
}

static NTSTATUS RunOff(MT_HOST *H, ULONG Op)
{
    NTSTATUS st;

    GateTake(H);
    DvfsQuiet(H);
    st = Run(H, Op);
    GateGive(H);
    return st;
}

NTSTATUS MtHostPowerOff(MT_HOST *H)
{
    return RunOff(H, RUN_OFF);
}

NTSTATUS MtHostPowerIdle(MT_HOST *H)
{
    return RunOff(H, RUN_IDLE);
}

/* ---- DVFS ---- */

#define MT_DVFS_WORKER_WAIT_MS  5000u   /* the summary's clock when nothing changes */

static ULONG NowMs(void)
{
    return (ULONG)(KeQueryInterruptTime() / 10000);
}

static void TimerArm(MT_HOST *H)
{
    EXT_SET_PARAMETERS sp;

    ExInitializeSetTimerParameters(&sp);
    ExSetTimer(H->Timer, -(LONGLONG)MT_GOV_PERIOD_US * 10, 0, &sp);
}

/* The governor's tick, DISPATCH_LEVEL: the busy time since the last one,
 * a decision, the next tick or none at idle. */
static EXT_CALLBACK DvfsTick;
static VOID DvfsTick(PEX_TIMER Timer, PVOID Context)
{
    MT_HOST *h = (MT_HOST *)Context;
    MT_DVFS *d = &h->Dvfs;
    ULONG64 now, busy, spanUs, busyUs;
    LONG want;
    ULONG cur, next;
    UNREFERENCED_PARAMETER(Timer);

    if (InterlockedCompareExchange(&h->Ticking, 1, 0) != 0)
        return;
    if (InterlockedCompareExchange(&h->Live, 0, 0) == 0) {
        InterlockedExchange(&h->Ticking, 0);
        return;
    }
    now = (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
    if (!MtLoadBusy(&h->Load, now, &busy)) {
        /* The job path is in the middle of a change on this processor:
         * this sample is skipped. */
        TimerArm(h);
        InterlockedExchange(&h->Ticking, 0);
        return;
    }
    if (InterlockedExchange(&h->Rebase, 0) != 0 || now <= h->LastNow) {
        h->LastBusy = busy;
        h->LastNow = now;
        TimerArm(h);
        InterlockedExchange(&h->Ticking, 0);
        return;
    }
    spanUs = (now - h->LastNow) * 1000000u / h->QpcHz;
    busyUs = busy > h->LastBusy ? (busy - h->LastBusy) * 1000000u / h->QpcHz : 0;
    h->LastBusy = busy;
    h->LastNow = now;

    if (d->Mode == MT_DVFS_OFF) {
        /* A change failed: no tick until the next start. */
        InterlockedExchange(&h->Ticking, 0);
        return;
    }
    want = InterlockedCompareExchange(&h->Want, -1, -1);
    cur = want >= 0 ? (ULONG)want : d->Mode == MT_DVFS_SHADOW ? d->Shadow : h->Power.Opp;
    next = MtDvfsTick(d, cur, busyUs, spanUs);
    if (next != cur) {
        InterlockedExchange(&h->Want, (LONG)next);
        KeSetEvent(&h->Wake, IO_NO_INCREMENT, FALSE);
    } else if (next == MT_OPP_FIXED && MtGovLoad(&d->Gov) == 0 && !h->Load.Running) {
        /* Idle at the slowest row: no tick until work comes. A chain that
         * started meanwhile found Parked clear and did not wake it: looked
         * at again after Parked is set. */
        InterlockedExchange(&h->Parked, 1);
        if (h->Load.Running && InterlockedCompareExchange(&h->Parked, 0, 1) == 1) {
            InterlockedExchange(&h->Rebase, 1);
            TimerArm(h);
        }
        InterlockedExchange(&h->Ticking, 0);
        return;
    }
    if (InterlockedCompareExchange(&h->Live, 0, 0) != 0)
        TimerArm(h);
    InterlockedExchange(&h->Ticking, 0);
}

/* The GPU on: the governor from a new span. Inside the gate. */
static void DvfsLive(MT_HOST *H)
{
    if (H->Timer == NULL)
        return;
    InterlockedExchange(&H->Want, -1);
    InterlockedExchange(&H->Parked, 0);
    InterlockedExchange(&H->Rebase, 1);
    InterlockedExchange(&H->Live, 1);
    TimerArm(H);
}

/* The GPU going off, or DVFS stopping: no tick runs or starts after
 * this. PASSIVE_LEVEL. */
static void DvfsQuiet(MT_HOST *H)
{
    LARGE_INTEGER ms;

    if (H->Timer == NULL)
        return;
    InterlockedExchange(&H->Live, 0);
    ExCancelTimer(H->Timer, NULL);
    ms.QuadPart = -10000;
    while (InterlockedCompareExchange(&H->Ticking, 0, 0) != 0)
        KeDelayExecutionThread(KernelMode, FALSE, &ms);
    ExCancelTimer(H->Timer, NULL);
    InterlockedExchange(&H->Want, -1);
}

/* Inside the gate: Fn with the lease entered if it may touch the GPU's
 * rails and clock. Enter refused MT_DVFS_ENTER_FAILS times in a row turns
 * DVFS off. */
#define DVFS_SET    0u
#define DVFS_CAP    1u

static NTSTATUS DvfsDo(MT_HOST *H, ULONG Op, ULONG Arg)
{
    MT_DVFS *d = &H->Dvfs;
    BOOLEAN lease;
    NTSTATUS st;

    /* What MtDvfsSetOpp and MtDvfsCap will change on the GPU, and only
     * that, goes inside the lease. */
    if (Op == DVFS_SET)
        lease = Arg >= d->Top && Arg <= MT_OPP_FIXED && (Arg > d->Cap ? Arg : d->Cap) != H->Power.Opp;
    else
        lease = MtOppCapPercent(Arg > 100 ? 100u : Arg, d->Top) > H->Power.Opp;
    lease = lease && d->Mode == MT_DVFS_ON && H->Power.On && !H->Power.Uncertain && !H->Power.OppFault;
    if (lease) {
        st = H->Leased && !H->Poisoned ? H->Spm.Enter(H->Spm.Header.Context, H->Token) : STATUS_DEVICE_NOT_READY;
        if (!NT_SUCCESS(st)) {
            H->EnterFails++;
            if (H->EnterFails <= MT_DVFS_REFUSED_FIRST)
                MtRecPut(H->Rec, MT_STEP_SPM_ENTER, st, 2, H->EnterFails, H->Leased, H->Poisoned);
            if (H->EnterFails >= MT_DVFS_ENTER_FAILS) {
                d->Mode = MT_DVFS_OFF;
                d->Failed++;
            }
            return st;
        }
        H->EnterFails = 0;
    }
    st = Op == DVFS_SET ? MtDvfsSetOpp(d, &H->Power, Arg) : MtDvfsCap(d, &H->Power, Arg);
    if (lease)
        H->Spm.Leave(H->Spm.Header.Context, H->Token, FALSE);
    return st;
}

static KSTART_ROUTINE DvfsWorker;
static VOID DvfsWorker(PVOID Context)
{
    MT_HOST *h = (MT_HOST *)Context;
    LARGE_INTEGER wait;

    /* A change waits for nothing else the system runs at normal priority:
     * the governor's next sample is MT_GOV_PERIOD_US away. */
    (void)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    wait.QuadPart = -(LONGLONG)MT_DVFS_WORKER_WAIT_MS * 10000;
    while (InterlockedCompareExchange(&h->End, 0, 0) == 0) {
        LONG want;

        (void)KeWaitForSingleObject(&h->Wake, Executive, KernelMode, FALSE, &wait);
        if (InterlockedCompareExchange(&h->End, 0, 0) != 0)
            break;
        GateTake(h);
        /* Want stays set while the change is made, so the ticks meanwhile
         * go on from the row it goes to; cleared after, unless a tick
         * asked for another. */
        want = InterlockedCompareExchange(&h->Want, -1, -1);
        if (want >= 0 && h->Dvfs.Mode != MT_DVFS_OFF)
            (void)DvfsDo(h, DVFS_SET, (ULONG)want);
        if (want >= 0)
            (void)InterlockedCompareExchange(&h->Want, -1, want);
        MtDvfsSummary(&h->Dvfs, &h->Power, NowMs(), FALSE);
        GateGive(h);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void MtHostDvfsStart(MT_HOST *H, ULONG Asked, ULONG TopSetting, NTSTATUS St, const UCHAR *Buf, ULONG Len)
{
    ULONG source, top;
    NTSTATUS why;
    LARGE_INTEGER hz;

    if (H->DvfsStarted || !H->Leased)
        return;
    GateTake(H);
    /* The chip's segment, from LK's devinfo (the stock module's
     * efuse_segment_cell). */
    top = MtDvfsTopFrom(St, Buf, Len, TopSetting, &source, &why);
    MtDvfsStart(&H->Dvfs, &H->Power, Asked, top, source, why);
    H->DvfsStarted = TRUE;
    (void)KeQueryPerformanceCounter(&hz);
    H->QpcHz = hz.QuadPart > 0 ? (ULONG64)hz.QuadPart : 1;
    if (H->Dvfs.Mode != MT_DVFS_OFF) {
        HANDLE t;
        OBJECT_ATTRIBUTES oa;
        NTSTATUS st;

        KeInitializeEvent(&H->Wake, SynchronizationEvent, FALSE);
        H->Timer = ExAllocateTimer(DvfsTick, H, EX_TIMER_HIGH_RESOLUTION);
        st = H->Timer != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(st)) {
            InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
            st = PsCreateSystemThread(&t, THREAD_ALL_ACCESS, &oa, NULL, NULL, DvfsWorker, H);
            if (NT_SUCCESS(st)) {
                st = ObReferenceObjectByHandle(t, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                               (PVOID *)&H->Worker, NULL);
                if (!NT_SUCCESS(st)) {
                    /* It runs; told to end, it does, unseen. */
                    H->Worker = NULL;
                    InterlockedExchange(&H->End, 1);
                    KeSetEvent(&H->Wake, IO_NO_INCREMENT, FALSE);
                }
                ZwClose(t);
            }
        }
        if (!NT_SUCCESS(st)) {
            /* No timer or no worker: the fixed point, recorded. */
            if (H->Timer != NULL)
                ExDeleteTimer(H->Timer, TRUE, TRUE, NULL);
            H->Timer = NULL;
            H->Dvfs.Mode = MT_DVFS_OFF;
            MtRecPut(H->Rec, MT_STEP_DVFS_STOP, st, 0, 0,
                     H->Power.Opp | H->Dvfs.Cap << 8 | MT_DVFS_OFF << 16 | H->Dvfs.Shadow << 24, 0);
        } else if (H->Power.On) {
            DvfsLive(H);
        }
    }
    GateGive(H);
}

static void DvfsStop(MT_HOST *H)
{
    if (!H->DvfsStarted)
        return;
    if (H->Timer != NULL) {
        DvfsQuiet(H);
        ExDeleteTimer(H->Timer, TRUE, TRUE, NULL);
        H->Timer = NULL;
    }
    if (H->Worker != NULL) {
        InterlockedExchange(&H->End, 1);
        KeSetEvent(&H->Wake, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(H->Worker, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(H->Worker);
        H->Worker = NULL;
    }
    GateTake(H);
    MtDvfsSummary(&H->Dvfs, &H->Power, NowMs(), TRUE);
    MtDvfsStop(&H->Dvfs, &H->Power);
    H->DvfsStarted = FALSE;
    GateGive(H);
}

NTSTATUS MtHostSetOpp(MT_HOST *H, ULONG Level)
{
    NTSTATUS st;

    if (!H->DvfsStarted)
        return STATUS_NOT_SUPPORTED;
    GateTake(H);
    st = DvfsDo(H, DVFS_SET, Level);
    GateGive(H);
    return st;
}

ULONG MtHostCurrentOpp(MT_HOST *H)
{
    return H->Power.Opp;
}

NTSTATUS MtHostSetCap(MT_HOST *H, ULONG Percent)
{
    NTSTATUS st;

    if (!H->DvfsStarted)
        return STATUS_NOT_SUPPORTED;
    GateTake(H);
    st = DvfsDo(H, DVFS_CAP, Percent);
    GateGive(H);
    return st;
}

void MtHostDvfsWake(MT_HOST *H)
{
    if (H->Timer != NULL && InterlockedCompareExchange(&H->Live, 0, 0) != 0 &&
        InterlockedCompareExchange(&H->Parked, 0, 1) == 1) {
        InterlockedExchange(&H->Rebase, 1);
        TimerArm(H);
    }
}
