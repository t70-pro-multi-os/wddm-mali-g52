// SPDX-License-Identifier: GPL-2.0
/*
 * The WDDM version this driver reports (docs/WDDM2.md, phase P1, the probe).
 *
 * Since 2026-11-24 (docs/WDDM2.md 16.13) the driver is WDDM 2.0 without a
 * setting (MW2_WDDM_DEFAULT, the run G configuration), armed and confirmed
 * as a probe is. With
 *
 *   HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters
 *     WddmProbe   REG_DWORD   0x1300 (1.3, exactly as before 2.0 was the
 *                             default), 0x2000 (2.0), 0x2100 (2.1), ...
 *                             0x3100 (3.1)
 *
 * it reports that version in DXGK_DRIVERCAPS::WDDMVersion and passes the
 * matching DXGKDDI_INTERFACE_VERSION to DxgkInitialize. Nothing else about
 * the driver changes: the memory model is still WDDM 1.x physical mode (one
 * aperture segment, allocation and patch lists), so the probe measures only
 * what dxgkrnl and the D3D runtime say about the number.
 *
 * The value is read in DriverEntry, so it takes effect at the next boot (or
 * the next time the driver image is loaded).
 *
 * One-shot fallback. A version dxgkrnl refuses can leave the board without
 * a desktop, so a probe arms itself:
 *
 *   - DriverEntry with WddmProbe set writes WddmProbeArmed = WddmProbe,
 *     flushes it and reads it back. If it does not read back, the probe is
 *     not used this boot (WddmProbeArmFailed, WDDM 1.3): an unarmed 2.x
 *     boot that hangs would hang every boot after it.
 *   - A StartDevice that fails clears WddmProbeArmed: the driver has said
 *     no (a resource missing, the MT6789's start guard, a GPU that does not
 *     come up), nothing of the version was tried, and Windows goes on
 *     without it. A later start of the same load arms again. (Until
 *     2026-12-22 the watchdog wrote stage 2 at its first second, 1 s to
 *     minutes before StartDevice on the T70 Pro, and two starts refused
 *     there for a missing resource sent the driver to 1.3.)
 *   - From a StartDevice that succeeded on, the probe's watchdog thread
 *     (probe.c) writes WddmProbeStage as the boot gets further (2 started,
 *     3 presented, 15 TDR storm), and clears WddmProbeArmed and writes
 *     WddmProbeConfirmed once the boot is good by Mw2Confirm (wddm2plan.h):
 *     60 renders, a job done by the GPU, 10 frames on the screen, 20 s up,
 *     no DDI stuck, fewer than three TDRs. (Until 2026-11-24: 300 renders
 *     and 120 s, and a power cut in those two minutes counted as a hang.)
 *   - If DriverEntry finds WddmProbeArmed equal to WddmProbe, the last boot
 *     with this value never confirmed. An explicit WddmProbe then falls back
 *     at once: it deletes WddmProbe, writes WddmProbeFellBack = the refused
 *     value, WddmProbeFellBackBoot = the journal number of that boot and
 *     WddmProbeFellBackReason, and starts as WDDM 1.3.
 *   - The default (no WddmProbe) judges that boot by its stage first: no
 *     frame or a TDR storm is a failure (WddmProbeHardMisses), frames and
 *     then nothing is a cut (WddmProbeSoftMisses). It falls back after two
 *     failures in a row or three unconfirmed boots of any kind in a row,
 *     and otherwise runs 2.0 again. WddmProbeLastMiss keeps the class of
 *     the last one; m5test wddm and the "WDDM fallback reason" counter
 *     show why. docs/WDDM2.md 16.14.
 *   - Every 2.x boot re-arms, a confirmed one too: a later boot that hangs
 *     also costs only itself.
 *
 *   - A fallback of the default (no WddmProbe) also writes
 *     WddmProbeFellBackBuild = MW_BUILD. While WddmProbeFellBack and it
 *     match the default and this build, the driver stays at 1.3
 *     (MW_PROBE_STAYED_BACK) without arming: no alternating 2.0 and 1.3
 *     boots. A new package tries 2.0 once more; wddm-probe set/default
 *     clear it.
 *   - On the MT6789 a boot at 1.3 is armed and counted as well: its one
 *     screen is dark when this driver fails, and below 1.3 there is only
 *     Basic Display. At the same limits it writes WddmProbeRefusedBuild =
 *     MW_BUILD, and that build's starts are refused (MW_PROBE_REFUSED,
 *     adapter.c) before anything of the hardware is touched.
 *
 * So a refused probe costs one boot, a refused default two or three.
 * WddmProbeKeep = 1 turns the arming off (for repeating a probe that is
 * known to start; never for a first test). The decisions are wddm2plan.h's,
 * checked by tests/wddm2-host.
 *
 * Everything written here is in the service's Parameters key, not in the
 * device's Device Parameters: DriverEntry runs before there is a device.
 * StartDevice copies the result into the usual trace (Device
 * Parameters\maliwddm: WddmVersion, DdiInterface, WddmProbe).
 */
#include "maliwddm.h"
#include "wddm2.h"

C_ASSERT(DXGKDDI_WDDMv1_3 == MW2_WDDM_1_3);
C_ASSERT(DXGKDDI_WDDMv2 == MW2_WDDM_2_0);

typedef struct {
    ULONG Caps;         /* DXGK_DRIVERCAPS::WDDMVersion */
    ULONG Interface;    /* DRIVER_INITIALIZATION_DATA::Version */
} MW_WDDM_LEVEL;

static const MW_WDDM_LEVEL Levels[] = {
    { DXGKDDI_WDDMv1_3, DXGKDDI_INTERFACE_VERSION_WDDM1_3 },
    { DXGKDDI_WDDMv2,   DXGKDDI_INTERFACE_VERSION_WDDM2_0 },
    { DXGKDDI_WDDMv2_1, DXGKDDI_INTERFACE_VERSION_WDDM2_1 },
    { DXGKDDI_WDDMv2_2, DXGKDDI_INTERFACE_VERSION_WDDM2_2 },
    { DXGKDDI_WDDMv2_3, DXGKDDI_INTERFACE_VERSION_WDDM2_3 },
    { DXGKDDI_WDDMv2_4, DXGKDDI_INTERFACE_VERSION_WDDM2_4 },
    { DXGKDDI_WDDMv2_5, DXGKDDI_INTERFACE_VERSION_WDDM2_5 },
    { DXGKDDI_WDDMv2_6, DXGKDDI_INTERFACE_VERSION_WDDM2_6 },
    { DXGKDDI_WDDMv2_7, DXGKDDI_INTERFACE_VERSION_WDDM2_7 },
    { DXGKDDI_WDDMv2_8, DXGKDDI_INTERFACE_VERSION_WDDM2_8 },
    { DXGKDDI_WDDMv2_9, DXGKDDI_INTERFACE_VERSION_WDDM2_9 },
    { DXGKDDI_WDDMv3_0, DXGKDDI_INTERFACE_VERSION_WDDM3_0 },
    /* The highest Windows 11 23H2 knows (22H2 = 3.1; 23H2 did not change
     * it). 3.2 is 24H2, which cannot run on the RK3576's Cortex-A72. */
    { DXGKDDI_WDDMv3_1, DXGKDDI_INTERFACE_VERSION_WDDM3_1 },
};

ULONG MwWddmVersion = DXGKDDI_WDDMv1_3;
ULONG MwDdiInterface = DXGKDDI_INTERFACE_VERSION_WDDM1_3;
ULONG MwWddmProbe;              /* the 2.x version in effect (WddmProbe's or the default), 0 at 1.3 */
BOOLEAN MwWddmDefault;          /* MwWddmProbe is the default, no WddmProbe value */
BOOLEAN MwWddmRk3588;           /* GPU0 is an RK3588's: Mw2DefaultFor's default */
ULONG MwWddmProbeResult;        /* see MW_PROBE_* in maliwddm.h */
ULONG MwWddmFallbackReason;     /* MW2_REASON_*: why this boot is 1.3 (m5test wddm, pcw.c) */

ULONG MwProbeWatchdog;
ULONG MwProbeUart;
ULONG64 MwProbeUartBase;        /* 0: the SoC's debug UART (malisoc.c), RK3576 UART0 0x2AD40000 */
ULONG MwWddm2Shape = MW_SHAPE_PHYSICAL;
ULONG MwWddm2Budget = 1;
ULONG MwWddm2LocalBudget = 1;
MW2_PLAN MwPlan;
ULONG MwGpuMmuPtSegment = 1;
ULONG MwPagingMarker = 1;
ULONG MwWddm2PowerDdis = 1;
ULONG MwWddm2RotOffset = 1;
ULONG MwWddm2AcquireHandle = 1;

/* The version on trial, which WddmProbeArmed holds while a start is
 * unproven (never with ArmKeep, WddmProbeKeep), and how far this one is.
 * DriverEntry arms the first. */
static ULONG ArmLevel, ArmKeep, ArmStage;
static volatile LONG Trial;
#define TRIAL_NONE          0   /* no version is */
#define TRIAL_ARMED         1   /* before StartDevice, or in it */
#define TRIAL_FAILED        2   /* it failed: disarmed until the next one */
#define TRIAL_STARTED       3   /* it succeeded: the watchdog judges what follows */
#define TRIAL_CONFIRMED     4

/* The counters a start is judged by, from where they stood when it
 * succeeded, at Since (interrupt time). */
typedef struct {
    ULONG Renders, Jobs, Presents, Tdrs;
    ULONG64 Since;
} MW_TRIAL_COUNTS;

static MW_TRIAL_COUNTS TrialFrom;

/* "<service key>\Parameters", kept from DriverEntry for the confirm. */
static WCHAR ParamsBuf[512];
static UNICODE_STRING ParamsPath;

/* The same key for the MT6789's start guard (mt6789.c). */
PUNICODE_STRING MwParamsKey(void)
{
    return &ParamsPath;
}

static NTSTATUS OpenParams(ACCESS_MASK Access, HANDLE *Key)
{
    OBJECT_ATTRIBUTES oa;

    if (ParamsPath.Length == 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    InitializeObjectAttributes(&oa, &ParamsPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    return ZwCreateKey(Key, Access, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

static ULONG ParamRead(PCWSTR Name, ULONG Default)
{
    HANDLE key;
    UNICODE_STRING name;
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; ULONG Pad; } v;
    ULONG len, value = Default;

    if (!NT_SUCCESS(OpenParams(KEY_READ, &key)))
        return Default;
    RtlInitUnicodeString(&name, Name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &name, KeyValuePartialInformation, &v, sizeof(v), &len)) &&
        v.Info.Type == REG_DWORD && v.Info.DataLength == sizeof(ULONG))
        value = *(ULONG UNALIGNED *)v.Info.Data;
    ZwClose(key);
    return value;
}

static void ParamWrite(PCWSTR Name, ULONG Value)
{
    HANDLE key;
    UNICODE_STRING name;

    if (!NT_SUCCESS(OpenParams(KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&name, Name);
    (void)ZwSetValueKey(key, &name, 0, REG_DWORD, &Value, sizeof(Value));
    /* To disk now: the point of the arming is to survive a bugcheck. */
    (void)ZwFlushKey(key);
    ZwClose(key);
}

static void ParamDelete(PCWSTR Name)
{
    HANDLE key;
    UNICODE_STRING name;

    if (!NT_SUCCESS(OpenParams(KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&name, Name);
    (void)ZwDeleteValueKey(key, &name);
    (void)ZwFlushKey(key);
    ZwClose(key);
}

/* DriverEntry runs before there is a device: an RK3588's GPU0 is known by
 * its ACPI enumeration, which exists before the driver of the device that
 * made it is loaded. Read only. */
static BOOLEAN Rk3588Enumerated(void)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\RKCP7410");
    OBJECT_ATTRIBUTES oa;
    HANDLE key;

    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_READ, &oa)))
        return FALSE;
    ZwClose(key);
    return TRUE;
}

static const MW_WDDM_LEVEL *FindLevel(ULONG Caps)
{
    for (ULONG i = 0; i < RTL_NUMBER_OF(Levels); i++)
        if (Levels[i].Caps == Caps)
            return &Levels[i];
    return NULL;
}

static void Arm(void)
{
    ArmStage = MW2_STAGE_ARMED;
    if (!ArmKeep) {
        ParamWrite(L"WddmProbeStage", ArmStage);
        ParamWrite(L"WddmProbeArmed", ArmLevel);
    }
    InterlockedExchange(&Trial, TRIAL_ARMED);
}

#ifdef MALI_SOC_MT6789
/* Older MT6789 packages wrote a DWORD zero. Preserve other scheduler
 * policies and retry transient registry errors on a later driver load. */
static void SchedulerLegacyClean(void)
{
    UNICODE_STRING scheduler = RTL_CONSTANT_STRING(
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\Scheduler");
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"EnablePreemption");
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; ULONG Pad; } value;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    ULONG length;
    NTSTATUS status;

    if (ParamRead(L"LegacySchedulerCleaned", 0) != 0)
        return;
    InitializeObjectAttributes(&oa, &scheduler, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_QUERY_VALUE | KEY_SET_VALUE, &oa);
    if (NT_SUCCESS(status)) {
        status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, &value, sizeof(value), &length);
        if (NT_SUCCESS(status) && value.Info.Type == REG_DWORD && value.Info.DataLength == sizeof(ULONG) &&
            *(ULONG UNALIGNED *)value.Info.Data == 0)
            status = ZwDeleteValueKey(key, &name);
        ZwClose(key);
    }
    if (NT_SUCCESS(status) || status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND)
        ParamWrite(L"LegacySchedulerCleaned", 1);
}
#endif

void MwVersionInit(PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING suffix = RTL_CONSTANT_STRING(L"\\Parameters");
    const MW_WDDM_LEVEL *level;
    MW2_BOOT_IN in;
    MW2_BOOT_OUT out;
    ULONG boots;

    Mw2Plan(DXGKDDI_WDDMv1_3, 0, 0, &MwPlan);
    RtlInitEmptyUnicodeString(&ParamsPath, ParamsBuf, sizeof(ParamsBuf));
    if (RegistryPath == NULL || !NT_SUCCESS(RtlAppendUnicodeStringToString(&ParamsPath, RegistryPath)) ||
        !NT_SUCCESS(RtlAppendUnicodeStringToString(&ParamsPath, &suffix))) {
        ParamsPath.Length = 0;
        MwWddmProbeResult = MW_PROBE_NO_KEY;
        return;
    }

    /* The probe's instruments (probe.c); read whatever the version. */
    MwProbeWatchdog = ParamRead(L"ProbeWatchdog", 0);
    MwProbeUart = ParamRead(L"ProbeUart", 0);
    MwProbeUartBase = ParamRead(L"ProbeUartBase", (ULONG)MwProbeUartBase);
    MwWddm2Shape = ParamRead(L"Wddm2Shape", MW_SHAPE_PHYSICAL);
    MwWddm2Budget = ParamRead(L"Wddm2Budget", 1);
    MwWddm2LocalBudget = ParamRead(L"Wddm2LocalBudget", 1);
    MwGpuMmuPtSegment = ParamRead(L"GpuMmuPtSegment", 1);
    MwPagingMarker = ParamRead(L"PagingMarker", 1);
    MwWddm2PowerDdis = ParamRead(L"Wddm2PowerDdis", 1);
    MwWddm2RotOffset = ParamRead(L"Wddm2RotOffset", 1);
    MwWddm2AcquireHandle = ParamRead(L"Wddm2AcquireHandle", 1);

#ifdef MALI_SOC_MT6789
    SchedulerLegacyClean();
#endif

    /* The decision itself is wddm2plan.h's, checked by tests/wddm2-host. */
    in.Want = ParamRead(L"WddmProbe", 0);
    MwWddmRk3588 = Rk3588Enumerated();
    in.Default = Mw2DefaultFor(MwWddmRk3588);
    level = FindLevel(Mw2Wanted(in.Want, in.Default));
    in.Known = level != NULL;
    in.Armed = ParamRead(L"WddmProbeArmed", 0);
    in.Keep = ParamRead(L"WddmProbeKeep", 0);
    in.FellBack = ParamRead(L"WddmProbeFellBack", 0);
    in.FellBackBuild = ParamRead(L"WddmProbeFellBackBuild", 0xFFFFFFFF);
    in.Build = (ULONG)MW_BUILD;
    in.Stage = ParamRead(L"WddmProbeStage", 0);
    in.HardMisses = ParamRead(L"WddmProbeHardMisses", 0);
    in.SoftMisses = ParamRead(L"WddmProbeSoftMisses", 0);
#ifdef MALI_SOC_MT6789
    in.CountLast = 1;
#else
    in.CountLast = 0;
#endif
    in.RefusedBuild = ParamRead(L"WddmProbeRefusedBuild", 0xFFFFFFFF);
    Mw2BootDecide(&in, &out);
    /* How the last armed boot ended, when it never confirmed, and the
     * misses in a row (wddm2plan.h): kept whatever is decided. */
    if (out.Class != MW2_CLASS_NONE)
        ParamWrite(L"WddmProbeLastMiss", out.Class);
    if (out.HardMisses != in.HardMisses)
        ParamWrite(L"WddmProbeHardMisses", out.HardMisses);
    if (out.SoftMisses != in.SoftMisses)
        ParamWrite(L"WddmProbeSoftMisses", out.SoftMisses);
    if (Mw2Wanted(in.Want, in.Default) == MW2_WDDM_1_3)
        MwWddmFallbackReason = MW2_REASON_FORCED;
    else if (out.Result == MW_PROBE_STAYED_BACK)
        MwWddmFallbackReason = ParamRead(L"WddmProbeFellBackReason", MW2_REASON_NONE);

    if (out.Result == MW_PROBE_UNKNOWN)
        ParamWrite(L"WddmProbeUnknown", in.Want);
    if (out.FallBack) {
        /* The last boot with this version never reached a confirmed
         * desktop. The boot journal of that boot (Probe\Boot<n>) is left
         * alone for reading. WddmProbeFellBackBuild keeps a default that
         * fell back at 1.3 until another package is installed. */
        if (in.Want != 0)
            ParamDelete(L"WddmProbe");
        ParamWrite(L"WddmProbeArmed", 0);
        ParamWrite(L"WddmProbeFellBack", out.Wanted);
        ParamWrite(L"WddmProbeFellBackBuild", (ULONG)MW_BUILD);
        ParamWrite(L"WddmProbeFellBackBoot", ParamRead(L"ProbeBoots", 0));
        ParamWrite(L"WddmProbeFellBackReason", out.Reason);
        MwWddmFallbackReason = out.Reason;
    }
    if (out.Refuse) {
        ParamWrite(L"WddmProbeArmed", 0);
        ParamWrite(L"WddmProbeRefusedBuild", (ULONG)MW_BUILD);
        MwWddmFallbackReason = out.Reason;
    }
    if (out.Arm != 0) {
        ArmLevel = out.Arm;
        ArmKeep = in.Keep;
        Arm();
        out.Result = Mw2BootArmed(out.Result, in.Keep, ParamRead(L"WddmProbeArmed", 0), out.Arm);
        if (out.Result == MW_PROBE_ARM_FAILED) {
            ParamWrite(L"WddmProbeArmFailed", out.Wanted);
            Trial = TRIAL_NONE;
        }
    }
    MwWddmProbeResult = out.Result;
    if (out.Result != MW_PROBE_ACTIVE)
        return;

    MwWddmVersion = level->Caps;
    MwDdiInterface = level->Interface;
    MwWddmProbe = out.Wanted;     /* "in effect": WddmProbe's value, or the default */
    MwWddmDefault = in.Want == 0;
    /* Wddm2LocalBudget 0 ("nonlocalbudget"): the segment in the non-local
     * budget group, as run F (build 345), which left the local group's
     * budget 0 and bugchecked 0x7E in dxgmms2's LogMemoryState. */
    Mw2Plan(MwWddmVersion, MwWddm2Shape, Mw2BudgetMode(MwWddm2Budget, MwWddm2LocalBudget), &MwPlan);
    /* Wddm2PowerDdis 0 (wddm-probe "nopowerddi") leaves the two DDIs out
     * again, to see dxgkrnl refuse the start cleanly (WDDM2.md 16.6). */
    if (MwWddm2PowerDdis == 0)
        MwPlan.PowerDdis = 0;
    /* Wddm2RotOffset 0 ("norotoffset"): paths without Offset0, as build 325,
     * which bugchecked 0x113/0x1C in EnumVidPnCofuncModality. */
    if (MwWddm2RotOffset == 0)
        MwPlan.RotationOffset0 = 0;
    /* Wddm2AcquireHandle 0 ("gethandledata"): DxgkCbGetHandleData as at 1.3,
     * which build 330 showed resolving nothing at 2.0. */
    if (MwWddm2AcquireHandle == 0)
        MwPlan.AcquireHandleData = 0;

    /* The boot journal (probe.c), from here on: a hang anywhere after
     * DriverEntry leaves the last DDI it entered on disk. */
    boots = ParamRead(L"ProbeBoots", 0) + 1;
    ParamWrite(L"ProbeBoots", boots);
    MwBcInit(RegistryPath, boots, Mw2JournalMax(in.Want, ParamRead(L"ProbeJournalMax", 0xFFFFFFFF)));
    MwBc("DriverEntry: WddmProbe 0x%x%hs armed (keep %u), interface 0x%x, shape %u, budget %u, local budget %u, build %u",
         MwWddmProbe, MwWddmDefault ? " (the default)" : "", in.Keep, MwDdiInterface, MwWddm2Shape, MwWddm2Budget, MwWddm2LocalBudget, (ULONG)MW_BUILD);
    MwBc("plan: nodes %u, paging node %u (engine %u), VPR paging node %u, GpuMmu %u, VA %u, "
         "TDR %u, segment aperture %u cpuvisible %u apptarget %u nonlocal %u local %u (flags 0x%x), "
         "CalibrateGpuClock+SetStablePowerState %u (interface needs them: %u), "
         "rotation Offset0 %u (path-independent rotation: %u), AcquireHandleData %u",
         MwPlan.Nodes, MwPlan.PagingNode, MwPlan.Engine[MwPlan.PagingNode], MwPlan.VprPagingNode,
         MwPlan.GpuMmu, MwPlan.VirtualAddressing, MwPlan.PerEngineTdr, MwPlan.SegAperture,
         MwPlan.SegCpuVisible, MwPlan.SegApplicationTarget, MwPlan.SegNonLocalBudget,
         MwPlan.SegLocalBudget, Mw2SegmentFlags(&MwPlan),
         MwPlan.PowerDdis, Mw2NeedsPowerDdis(MwDdiInterface),
         MwPlan.RotationOffset0, Mw2PathIndependentRotation(MwDdiInterface), MwPlan.AcquireHandleData);
}

static void Counts(const MW_ADAPTER *A, MW_TRIAL_COUNTS *C)
{
    C->Renders = A->Renders;
    /* Without a GPU (an RK35xx board whose GPU did not come up)
     * submissions complete without running. */
    C->Jobs = A->GpuUp ? A->JobsDone : A->Submits;
    /* Those the screen got: not a flip while it is to stay blank, nor one
     * the scan-out cannot show or whose pixels are gone. */
    C->Presents = A->Flips - A->WhyInvisible - A->FlipCopySkips + A->PresentsShown;
    C->Tdrs = (ULONG)A->TdrCount;
    C->Since = KeQueryInterruptTime();
}

/* StartDevice, first. DriverEntry armed the first start of this load, and
 * one that failed is over: the next is armed like it. After a stop the
 * watchdog waits for this one's success. PASSIVE_LEVEL. */
void MwVersionStarting(void)
{
    if (Trial == TRIAL_FAILED)
        Arm();
    else
        (void)InterlockedCompareExchange(&Trial, TRIAL_ARMED, TRIAL_STARTED);
}

/* StartDevice's end, PASSIVE_LEVEL. One that failed is no miss, and waits
 * for the disk to say so; one that succeeded is the watchdog's to judge. */
void MwVersionStarted(const MW_ADAPTER *A, NTSTATUS Status)
{
    if (Trial != TRIAL_ARMED)
        return;
    if (NT_SUCCESS(Status)) {
        Counts(A, &TrialFrom);
        InterlockedExchange(&Trial, TRIAL_STARTED);
    } else {
        InterlockedExchange(&Trial, TRIAL_FAILED);
        ParamWrite(L"WddmProbeArmed", 0);
        MwBc("StartDevice failed: 0x%08x; WddmProbeArmed cleared, no miss", (ULONG)Status);
    }
}

/* A start is armed and not confirmed yet. Any IRQL. */
BOOLEAN MwVersionPending(void)
{
    return Trial == TRIAL_ARMED || Trial == TRIAL_STARTED;
}

/* From the probe's watchdog thread, once a second, at PASSIVE_LEVEL. How
 * far an armed boot has got since StartDevice succeeded goes into
 * WddmProbeStage, flushed, at each step: what the next DriverEntry judges a
 * boot that never confirmed by (wddm2plan.h). A boot is good when
 * Mw2Confirm says so: renders, a job done, frames on the screen, 20 s up,
 * nothing stuck, no TDR storm. Until then WddmProbeArmed stays set. */
void MwVersionConfirmCheck(const MW_ADAPTER *A, BOOLEAN Stuck)
{
    MW_TRIAL_COUNTS c;
    ULONG next, s;

    if (Trial != TRIAL_STARTED)
        return;
    Counts(A, &c);
    c.Renders -= TrialFrom.Renders;
    c.Jobs -= TrialFrom.Jobs;
    c.Presents -= TrialFrom.Presents;
    if ((LONG)c.Presents < 0)
        c.Presents = 0;         /* a flip shown again can be dropped again */
    c.Tdrs -= TrialFrom.Tdrs;
    s = (ULONG)((c.Since - TrialFrom.Since) / 10000000);
    next = Mw2StageNow(ArmStage, c.Presents, c.Tdrs);
    if (next != 0) {
        ArmStage = next;
        ParamWrite(L"WddmProbeStage", ArmStage);
        MwBc("stage %u at %u s: %u renders, %u jobs, %u presents, %u TDRs", ArmStage, s, c.Renders, c.Jobs,
             c.Presents, c.Tdrs);
    }
    if (!Mw2Confirm(c.Renders, c.Jobs, c.Presents, s, Stuck ? 1u : 0u, c.Tdrs) ||
        InterlockedCompareExchange(&Trial, TRIAL_CONFIRMED, TRIAL_STARTED) != TRIAL_STARTED)
        return;
    ParamWrite(L"WddmProbeArmed", 0);
    ParamWrite(L"WddmProbeConfirmed", ArmLevel);
    ParamWrite(L"WddmProbeHardMisses", 0);
    ParamWrite(L"WddmProbeSoftMisses", 0);
    MwBc("confirmed: %u renders, %u jobs, %u presents, %u s up; WddmProbeArmed cleared%hs", c.Renders, c.Jobs,
         c.Presents, s, MwWddmDefault ? "; the journal ends here (the default)" : "");
    /* A daily-driver boot: nothing more into the registry journal. */
    if (MwWddmDefault)
        MwBcEnd();
}

/* WDDM 2.6 makes this DDI mandatory ("Collect Diagnostic Info"). Its
 * arguments name the adapter by PDO, not by our context, so this answers
 * without touching any adapter state: an identifying description and no
 * private blob. */
NTSTATUS APIENTRY MwCollectDiagnosticInfo(IN_CONST_PDEVICE_OBJECT Pdo,
                                          DXGKARG_COLLECTDIAGNOSTICINFO *Arg)
{
    UNREFERENCED_PARAMETER(Pdo);
    if (Arg == NULL)
        return STATUS_INVALID_PARAMETER;
    (void)RtlStringCbPrintfA(Arg->BucketingString, sizeof(Arg->BucketingString),
                             "maliwddm_%u", (ULONG)MW_BUILD);
    (void)RtlStringCbPrintfA(Arg->DescriptionString, sizeof(Arg->DescriptionString),
                             "maliwddm build %u, WDDM 0x%x, type %u",
                             (ULONG)MW_BUILD, MwWddmVersion, (ULONG)Arg->Type);
    Arg->BufferSizeOut = 0;
    return STATUS_SUCCESS;
}
