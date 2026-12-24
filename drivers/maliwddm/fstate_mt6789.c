// SPDX-License-Identifier: GPL-2.0
/*
 * The GPU's runtime power on the MT6789 (fstate_calc.h): what dxgkrnl is
 * told (DRIVERCAPS, QAI 6 and 7), the two DDIs, the worker thread that
 * answers them at PASSIVE_LEVEL, and the adapter's own steps the state
 * machine runs. docs/MT6789-RUNTIME-POWER.md.
 *
 * Settings (Device Parameters, read once): RuntimePower 0 declares no
 * runtime power management (the GPU then goes off only outside D0, as
 * before); RuntimePowerTrace 1 records every transition step by step.
 */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

/* {F01AE6C0-703B-41C0-A0C5-937FF36F3427}: the GPU's component, for a PEP. */
static const GUID MwFsGuid = { 0xf01ae6c0, 0x703b, 0x41c0, { 0xa0, 0xc5, 0x93, 0x7f, 0xf3, 0x6f, 0x34, 0x27 } };
/* Distinct PoFx component identity for the panel on VidPN target 0. */
static const GUID MwPanelFsGuid = { 0xa5dc61f6, 0xc6ab, 0x4fae, { 0x90, 0x5a, 0x60, 0x24, 0x6f, 0x8b, 0x33, 0x34 } };
C_ASSERT(FS_PANEL_POWER_UW == PO_FX_UNKNOWN_POWER);
#define MW_FS_COUNT (MW_RENDER_ONLY ? 1u : FS_COMPONENTS)

/* GUID_DXGKDDI_POWER_MANAGEMENT_PREPARE_TO_START, _STARTED and _STOPPED
 * (d3dkmddi.h), kept here so that this file does not need INITGUID. */
static const GUID FsPrepare = { 0xcba549d4, 0xcf3a, 0x445c, { 0x94, 0x68, 0x23, 0x83, 0xfd, 0x52, 0x31, 0x16 } };
static const GUID FsStarted = { 0x6c929c1d, 0x7d76, 0x4538, { 0x93, 0xad, 0x44, 0x9d, 0xc9, 0xfd, 0xc2, 0x39 } };
static const GUID FsStopped = { 0x0a9d9621, 0xbc21, 0x4dd4, { 0xa0, 0xfc, 0xd9, 0x76, 0xe4, 0x28, 0xf7, 0x38 } };

static ULONG64 NowUs(void)
{
    LARGE_INTEGER hz, t = KeQueryPerformanceCounter(&hz);
    ULONG64 f = (ULONG64)hz.QuadPart, c = (ULONG64)t.QuadPart;

    if (f == 0)
        return 0;
    return c / f * 1000000ull + c % f * 1000000ull / f;
}

/* ---- the adapter's steps (FS_IO) ---- */

static BOOLEAN IoQuiesce(void *Ctx, BOOLEAN Force, ULONG *Running, ULONG *Queued)
{
    return MwCommandGpuQuiesce((MW_ADAPTER *)Ctx, Force, Running, Queued);
}

static NTSTATUS IoCoresOff(void *Ctx)
{
    return MkGpuCoresOff(&((MW_ADAPTER *)Ctx)->Gpu);
}

static NTSTATUS IoPowerOff(void *Ctx, BOOLEAN KeepRails)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;

    if (!KeepRails)
        return MwMt6789PowerDown(a);
    a->Gpu.Powered = FALSE;
    return MtHostPowerIdle(&a->Mt.Host);
}

static NTSTATUS IoPowerOn(void *Ctx)
{
    return MwMt6789GpuOn((MW_ADAPTER *)Ctx);
}

static NTSTATUS IoInit(void *Ctx)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    NTSTATUS st = MkGpuInit(&a->Gpu);

    /* The first job after a power-on goes into the record: once per start
     * and after the detailed ones. */
    if (NT_SUCCESS(st) && a->Mt.Fs.Quiet)
        a->Gpu.JobNoted = TRUE;
    return st;
}

static void IoRelease(void *Ctx, BOOLEAN Lost)
{
    UNREFERENCED_PARAMETER(Lost);   /* the GPU is not ready then: Kick completes what waits */
    MwCommandGpuRelease((MW_ADAPTER *)Ctx);
}

static BOOLEAN IoUp(void *Ctx)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    return a->GpuUp && a->Gpu.Regs != NULL && !a->Mt.Host.Poisoned;
}

static BOOLEAN IoWaiting(void *Ctx)
{
    return ((MW_ADAPTER *)Ctx)->QCount != 0;
}

static ULONG IoResets(void *Ctx)
{
    return ((MW_ADAPTER *)Ctx)->HeldResets;
}

static void IoQuiet(void *Ctx, ULONG Level)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    PKTHREAD t = Level != FS_REC_ALL ? KeGetCurrentThread() : NULL;

    a->Mt.Fs.Quiet = t != NULL;
    a->Mt.Rec.Mute = Level == FS_REC_NONE;
    a->Mt.Rec.Quiet = t;
    a->LogQuiet = t;
}

static ULONG64 IoNowUs(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    return NowUs();
}

/* A transition in full is one sequence of the record (MT_REC), its BEGIN on
 * disk first when it is the worker's own: a hang in the first ones has to
 * stop the next start (docs/MT6789-RECORD.md), and only the F0 waits for
 * the disk. SetPowerState and a reset wait for no disk. */
static void IoRec(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    MT_REC *r = &a->Mt.Rec;

    if ((Step & MT_STEP_BEGIN) && !a->Mt.Fs.Quiet) {
        (void)MtRecBegin(r, Step & ~MT_STEP_BEGIN, A == FS_WHY_F1 || A == FS_WHY_F0 || A == FS_WHY_SUBMIT, A, B);
        return;
    }
    MwMt6789Rec(a, Step, Status, A, B, C, D);
    if ((Step == MT_STEP_RPM_OFF || Step == MT_STEP_RPM_ON) && r->Holder == KeGetCurrentThread())
        MtRecEnd(r);
}

/* ---- the worker ---- */

static KSTART_ROUTINE Worker;

/* Only the short state transitions hold Lock. A slow GPU reset runs with
 * Recovering set and no mutex or interrupt lock held; power changes wait
 * for RecoverIdle before touching the same registers or lease. */
static void LockReady(MW_FS *F)
{
    for (;;) {
        (void)KeWaitForSingleObject(&F->Lock, Executive, KernelMode, FALSE, NULL);
        if (!F->Recovering)
            return;
        KeReleaseMutex(&F->Lock, FALSE);
        (void)KeWaitForSingleObject(&F->RecoverIdle, Executive, KernelMode, FALSE, NULL);
    }
}

BOOLEAN MwFsStopping(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    KIRQL irql;
    BOOLEAN stop;

    KeAcquireSpinLock(&f->AskLock, &irql);
    stop = f->Stop;
    KeReleaseSpinLock(&f->AskLock, irql);
    return stop || A->Stopped;
}

BOOLEAN MwFsRecoveryBegin(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;

    LockReady(f);
    if (!f->Live || MwFsStopping(A)) {
        KeReleaseMutex(&f->Lock, FALSE);
        return FALSE;
    }
    f->Recovering = TRUE;
    KeClearEvent(&f->RecoverIdle);
    KeReleaseMutex(&f->Lock, FALSE);
    return TRUE;
}

void MwFsRecoveryEnd(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    BOOLEAN waits = FALSE;

    (void)KeWaitForSingleObject(&f->Lock, Executive, KernelMode, FALSE, NULL);
    /* The reset did not bring the GPU back (and no newer fault has asked for
     * another): its power off, and on again for what waits. */
    if (!A->Gpu.Ready && InterlockedCompareExchange(&A->GpuRecover, 0, 0) == 0 && !MwFsStopping(A)) {
        FsLost(&f->S);
        waits = A->QCount != 0;
    }
    f->Recovering = FALSE;
    KeSetEvent(&f->RecoverIdle, IO_NO_INCREMENT, FALSE);
    KeReleaseMutex(&f->Lock, FALSE);
    if (waits)
        MwFsWake(A);
}

static VOID Worker(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_FS *f = &a->Mt.Fs;
    ULONG wait = FS_FOREVER;

    /* Above the normal threads: dxgkrnl waits on it for an F0. */
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    for (;;) {
        LARGE_INTEGER due;
        KIRQL irql;
        BOOLEAN asked, wake, stop, complete;
        ULONG want;
        ULONG64 at;

        due.QuadPart = -(LONGLONG)wait * 10000;
        (void)KeWaitForSingleObject(&f->Event, Executive, KernelMode, FALSE, wait == FS_FOREVER ? NULL : &due);
        KeAcquireSpinLock(&f->AskLock, &irql);
        stop = f->Stop;
        asked = f->Asked && !stop;
        want = f->Want;
        at = f->AskedUs;
        wake = f->Wake;
        if (!stop)
            f->Asked = FALSE;
        f->Wake = FALSE;
        KeReleaseSpinLock(&f->AskLock, irql);
        if (stop)
            break;
        if (InterlockedCompareExchange(&a->GpuRecover, 0, 0) != 0 && MwFsRecoveryBegin(a)) {
            MwCommandGpuRecover(a);
            MwFsRecoveryEnd(a);
        }
        LockReady(f);
        if (MwFsStopping(a)) {
            KeReleaseMutex(&f->Lock, FALSE);
            /* The request taken above is MwFsStop's to complete. */
            KeAcquireSpinLock(&f->AskLock, &irql);
            f->Asked |= asked;
            KeReleaseSpinLock(&f->AskLock, irql);
            break;
        }
        wait = FsRun(&f->S, asked, want, at, wake, &complete);
        KeReleaseMutex(&f->Lock, FALSE);
        /* Outside the lock: dxgkrnl may answer it by calling in again. */
        if (complete)
            a->Dxgk.DxgkCbCompleteFStateTransition(a->Dxgk.DeviceHandle, FS_GPU);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- the adapter's life ---- */

void MwFsInit(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;

    KeInitializeMutex(&f->Lock, 0);
    KeInitializeSpinLock(&f->AskLock);
    KeInitializeEvent(&f->Event, SynchronizationEvent, FALSE);
    KeInitializeEvent(&f->RecoverIdle, NotificationEvent, TRUE);
}

BOOLEAN MwFsWanted(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;

    if (!f->Read && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        f->Wanted = MwSetting(A, L"RuntimePower", 1) != 0;
        f->DetailAll = MwSetting(A, L"RuntimePowerTrace", 0) != 0;
        f->Read = TRUE;
    }
    return f->Wanted;
}

void MwFsStart(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    FS_IO io;
    HANDLE h;
    OBJECT_ATTRIBUTES oa;
    KIRQL irql;
    NTSTATUS st = STATUS_SUCCESS;

    RtlZeroMemory(&io, sizeof(io));
    io.Ctx = A;
    io.Quiesce = IoQuiesce;
    io.CoresOff = IoCoresOff;
    io.PowerOff = IoPowerOff;
    io.PowerOn = IoPowerOn;
    io.Init = IoInit;
    io.Release = IoRelease;
    io.Up = IoUp;
    io.Waiting = IoWaiting;
    io.Resets = IoResets;
    io.Quiet = IoQuiet;
    io.NowUs = IoNowUs;
    io.Rec = IoRec;
    (void)MwFsWanted(A);
    A->GpuHeld = !A->Gpu.Powered;
    FsStart(&f->S, &io, A->Gpu.Powered, f->DetailAll);
    f->Stop = FALSE;
    f->Asked = f->Wake = FALSE;
    f->Live = TRUE;
    /* A fault still needs a PASSIVE recovery worker when runtime F-states
     * are disabled. Wanted controls what dxgkrnl sees, not this thread. */
    {
        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, Worker, A);
        if (NT_SUCCESS(st)) {
            st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&f->Thread, NULL);
            if (!NT_SUCCESS(st)) {
                /* Without its object it cannot be waited for: told to end now. */
                KeAcquireSpinLock(&f->AskLock, &irql);
                f->Stop = TRUE;
                KeReleaseSpinLock(&f->AskLock, irql);
                KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
                f->Thread = NULL;
            }
            ZwClose(h);
        }
        KeAcquireSpinLock(&f->AskLock, &irql);
        f->Worker = NT_SUCCESS(st);
        KeReleaseSpinLock(&f->AskLock, irql);
    }
    MwMt6789Rec(A, MT_STEP_RPM_DECLARE, st, f->Wanted, f->Wanted ? MW_FS_COUNT : 0, FS_F1_LATENCY_US,
                FS_F1_RESIDENCY_MS);
}

void MwFsStop(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    KIRQL irql;
    BOOLEAN asked, complete;
    ULONG want;

    if (!f->Live)
        return;
    KeAcquireSpinLock(&f->AskLock, &irql);
    f->Stop = TRUE;
    f->Worker = FALSE;
    KeReleaseSpinLock(&f->AskLock, irql);
    if (f->Thread != NULL) {
        KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(f->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(f->Thread);
        f->Thread = NULL;
    }
    KeAcquireSpinLock(&f->AskLock, &irql);
    asked = f->Asked;
    want = f->Want;
    f->Asked = f->Wake = FALSE;
    KeReleaseSpinLock(&f->AskLock, irql);
    LockReady(f);
    FsStop(&f->S, asked, want, (ULONG)A->Mt.Rec.Quieted, &complete);
    f->Live = FALSE;
    InterlockedExchange(&A->GpuRecover, 0);
    KeReleaseMutex(&f->Lock, FALSE);
    if (complete)
        A->Dxgk.DxgkCbCompleteFStateTransition(A->Dxgk.DeviceHandle, FS_GPU);
}

void MwFsDstate(MW_ADAPTER *A, BOOLEAN D0)
{
    MW_FS *f = &A->Mt.Fs;

    if (!f->Live)
        return;
    LockReady(f);
    FsDstate(&f->S, D0);
    KeReleaseMutex(&f->Lock, FALSE);
    /* The hold-off of a GPU left on in F1 is the worker's to time. */
    KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
}

void MwFsWake(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    KIRQL irql;

    KeAcquireSpinLock(&f->AskLock, &irql);
    if (f->Worker) {
        f->Wake = TRUE;
        KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&f->AskLock, irql);
}

void MwFsRecoverWake(MW_ADAPTER *A)
{
    MW_FS *f = &A->Mt.Fs;
    KIRQL irql;
    BOOLEAN available, stopping;

    KeAcquireSpinLock(&f->AskLock, &irql);
    stopping = f->Stop;
    available = f->Worker && !stopping;
    if (available)
        KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&f->AskLock, irql);
    if (!available) {
        /* No thread to recover on: what waits completes without running,
         * and what comes until D3 and D0 have cycled the GPU's power. Never
         * wait or reset at DPC level. During stop its own queue teardown
         * owns the hold. */
        InterlockedExchange(&A->GpuRecover, 0);
        if (!stopping)
            MwCommandGpuRelease(A);
        MwMt6789Rec(A, MT_STEP_RPM_REFUSED, STATUS_DEVICE_NOT_READY, 1, 0, 0, 0);
    }
}

/* ---- what dxgkrnl is told ---- */

NTSTATUS MwFsQuery(MW_ADAPTER *A, const DXGKARG_QUERYADAPTERINFO *Info)
{
    DXGK_POWER_RUNTIME_COMPONENT *c;
    FS_DESC d;
    NTSTATUS st;

    if (Info->Type == DXGKQAITYPE_NUMPOWERCOMPONENTS) {
        if (Info->pOutputData == NULL || Info->OutputDataSize < sizeof(UINT))
            return STATUS_BUFFER_TOO_SMALL;
        *(UINT *)Info->pOutputData = MwFsWanted(A) ? MW_FS_COUNT : 0;
        return STATUS_SUCCESS;
    }
    if (Info->pInputData == NULL || Info->InputDataSize != sizeof(UINT) || Info->pOutputData == NULL ||
        Info->OutputDataSize < sizeof(DXGK_POWER_RUNTIME_COMPONENT))
        return STATUS_INVALID_PARAMETER;
    const UINT index = *(const UINT *)Info->pInputData;
    if (index >= MW_FS_COUNT || !MwFsWanted(A))
        return STATUS_INVALID_PARAMETER;
    st = FsDescribe(index, &d);
    if (!NT_SUCCESS(st))
        return st;
    c = (DXGK_POWER_RUNTIME_COMPONENT *)Info->pOutputData;
    RtlZeroMemory(c, sizeof(*c));
    c->StateCount = d.States;
    for (ULONG i = 0; i < d.States; i++) {
        c->States[i].TransitionLatency = d.Latency[i];
        c->States[i].ResidencyRequirement = d.Residency[i];
        c->States[i].NominalPower = d.PowerUw[i];
    }
    if (index == FS_PANEL) {
        /* dxgkrnl tracks the target separately from its render engine.
         * MONITOR_REFRESH would require a self-refreshing display. */
        c->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_MONITOR;
        c->ComponentMapping.MonitorDesc.VidPnTargetID = FS_PANEL_TARGET;
        c->ComponentGuid = MwPanelFsGuid;
    } else {
        c->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_ENGINE;
        c->ComponentMapping.EngineDesc.NodeIndex = d.Node;
        /* The MFG power lease is handled by the PASSIVE_LEVEL worker. */
        c->Flags.DriverCompletesFStateTransition = 1;
        c->ComponentGuid = MwFsGuid;
    }
    (void)RtlStringCbCopyA((NTSTRSAFE_PSTR)c->ComponentName, sizeof(c->ComponentName), d.Name);
    c->ProviderCount = 0;
    return STATUS_SUCCESS;
}

/* ---- the DDIs, DISPATCH_LEVEL or below ---- */

NTSTATUS APIENTRY MwSetPowerComponentFState(IN_CONST_HANDLE DriverContext, UINT ComponentIndex, UINT FState)
{
    MW_ADAPTER *a = (MW_ADAPTER *)DriverContext;
    MW_FS *f = &a->Mt.Fs;
    NTSTATUS st = ComponentIndex < MW_FS_COUNT ? FsCheck(ComponentIndex, FState) : STATUS_INVALID_PARAMETER;
    BOOLEAN queued = FALSE;
    KIRQL irql;

    if (!NT_SUCCESS(st)) {
        MwMt6789Rec(a, MT_STEP_RPM_REFUSED, st, ComponentIndex, FState, 0, 0);
        return st;
    }
    /* No driver-completes flag on the monitor. Never queue a GPU job
     * or touch panel GPIOs for a monitor component notification. */
    if (ComponentIndex == FS_PANEL)
        return STATUS_SUCCESS;
    KeAcquireSpinLock(&f->AskLock, &irql);
    if (f->Worker) {
        f->Asked = TRUE;
        f->Want = FState;
        f->AskedUs = NowUs();
        KeSetEvent(&f->Event, IO_NO_INCREMENT, FALSE);
        queued = TRUE;
    } else {
        /* Before the start or after the stop: nothing of the GPU's to
         * change here, the stop or the start sees to its power. */
        f->S.F = FState;
        f->Inline++;
    }
    KeReleaseSpinLock(&f->AskLock, irql);
    if (!queued)
        a->Dxgk.DxgkCbCompleteFStateTransition(a->Dxgk.DeviceHandle, ComponentIndex);
    return STATUS_SUCCESS;
}

/* No PEP knows this GPU, so nothing but dxgkrnl's own notices comes here
 * (GUID_DXGKDDI_POWER_MANAGEMENT_*): taken note of. */
NTSTATUS APIENTRY MwPowerRuntimeControlRequest(IN_CONST_HANDLE DriverContext, IN LPCGUID PowerControlCode,
                                               IN OPTIONAL PVOID InBuffer, IN SIZE_T InBufferSize,
                                               OUT OPTIONAL PVOID OutBuffer, IN SIZE_T OutBufferSize,
                                               OUT OPTIONAL PSIZE_T BytesReturned)
{
    MW_ADAPTER *a = (MW_ADAPTER *)DriverContext;
    NTSTATUS st = STATUS_NOT_SUPPORTED;

    UNREFERENCED_PARAMETER(InBuffer);
    UNREFERENCED_PARAMETER(OutBuffer);
    if (BytesReturned != NULL)
        *BytesReturned = 0;
    if (PowerControlCode != NULL &&
        (IsEqualGUID(PowerControlCode, &FsPrepare) || IsEqualGUID(PowerControlCode, &FsStarted) ||
         IsEqualGUID(PowerControlCode, &FsStopped)))
        st = STATUS_SUCCESS;
    InterlockedIncrement((volatile LONG *)&a->Mt.Fs.Controls);
    MwMt6789Rec(a, MT_STEP_RPM_CONTROL, st, PowerControlCode != NULL ? PowerControlCode->Data1 : 0,
                (ULONG)InBufferSize, (ULONG)OutBufferSize, a->Mt.Fs.Controls);
    return st;
}

#endif
