// SPDX-License-Identifier: GPL-2.0
/* The MT6789 for maliwddm (Teclast T70 Pro): GPU0's resources by address,
 * the GPU's power and the record. The work is in drivers/common/mt6789*.c;
 * this file places it in the adapter's start, stop and power changes.
 *
 * The firmware leaves the GPU off. GPU0 depends on SPM0 (Mu-Silicium
 * MtkSpm), which owns SPM, INFRACFG_AO, TOPCKGEN, APMIXEDSYS and the PMIC
 * and lends their GPU part through its MFG power interface: the lease is
 * taken at the first power-on and kept until the adapter stops. The GPU
 * starts at the stock table's lowest point (390 MHz, VGPU 675 mV,
 * VSRAM_GPU 750 mV) and stays there unless the Mt6789Dvfs setting turns
 * DVFS on: then the governor moves it through the stock table by the
 * GPU's busy time, under the thermal cap (docs/MT6789-POWER.md).
 *
 * The GPU is optional to the adapter: a power-on that fails leaves it off
 * and the adapter displays without it, as upstream does without a GPU.
 * Without MFG_TOP or the Mali's own range in GPU0's resources the start
 * fails, recorded, before the display is taken over.
 *
 * Every step goes to the record ("Mt6789Record" in Device Parameters,
 * docs/MT6789-RECORD.md). */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

/* The CI run that built this image, 0 for a local build (adapter.c). */
#ifndef MW_BUILD
#define MW_BUILD 0
#endif

void MwMt6789Rec(MW_ADAPTER *A, ULONG Step, NTSTATUS Status, ULONG V0, ULONG V1, ULONG V2, ULONG V3)
{
    MtRecPut(&A->Mt.Rec, Step, Status, V0, V1, V2, V3);
}

/* StartDevice, first. */
NTSTATUS MwMt6789Open(MW_ADAPTER *A)
{
    MW_MT6789 *m = &A->Mt;
    DXGK_DEVICE_INFO info;
    MT_RES res[16];
    MT_RES_PICK pick;
    ULONG n = 0, total = 0;
    NTSTATUS st;

    if (!m->Opened) {
        MtRecOpen(&m->Rec, A->Pdo, MwDriverObject, 'W');
        m->Opened = TRUE;
    }
    A->Gpu.Rec = MtRecHook;
    A->Gpu.RecOwner = &m->Rec;
    MtRecPut(&m->Rec, MT_STEP_START, STATUS_SUCCESS, MW_BUILD, 0, 0, 0);

    /* The start guard (mt6789.h): a power sequence that hung the SoC at an
     * earlier start is not run again unless asked, and while the probation
     * is set this start is counted first and refused at its limit (a dark
     * panel hangs nothing the record could show). Refused, the start fails
     * here: before DxgkCbAcquirePostDisplayOwnership, with no display or
     * GPU register touched, so the GOP framebuffer stays as the firmware
     * set it for the basic display driver, which is what WDDM 1.2's PnP
     * rules ask of a start that fails on a UEFI system. */
    m->Refused = FALSE;
    st = MtGuardStart(&m->Rec, MwParamsKey());
    MwLog(A, L"Mt6789Guard", NT_SUCCESS(st) ? 0 : (ULONG)st);
    if (!NT_SUCCESS(st)) {
        m->Refused = TRUE;
        return st;
    }

    RtlZeroMemory(&pick, sizeof(pick));
    st = A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info);
    if (NT_SUCCESS(st)) {
        PCM_RESOURCE_LIST list = info.TranslatedResourceList;
        for (ULONG l = 0; list != NULL && l < list->Count; l++) {
            PCM_PARTIAL_RESOURCE_LIST p = &list->List[l].PartialResourceList;
            for (ULONG i = 0; i < p->Count; i++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &p->PartialDescriptors[i];
                if (d->Type != CmResourceTypeMemory)
                    continue;
                total++;
                if (n < ARRAYSIZE(res)) {
                    res[n].Start = (ULONG64)d->u.Memory.Start.QuadPart;
                    res[n].Length = d->u.Memory.Length;
                    n++;
                }
            }
        }
        st = MtResPick(res, n, &pick);
    }
    /* The accelerated panel build cannot safely take the boot display if
     * any of its scanout, DSI or PWM blocks are absent. The older resource
     * picker still accepts render-only configurations; this adapter does not. */
    if (NT_SUCCESS(st) && !MtResFullDisplay(pick.Have))
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    MtRecPut(&m->Rec, MT_STEP_RESOURCES, st, pick.Have, total, pick.Unknown, pick.Short);
    MwLog(A, L"Mt6789Resources", NT_SUCCESS(st) ? pick.Have : (ULONG)st);
    if (!NT_SUCCESS(st))
        return st;
    m->GpuPa.QuadPart = (LONGLONG)res[pick.Gpu].Start;
    m->MfgTopPa.QuadPart = (LONGLONG)res[pick.MfgTop].Start;
    return STATUS_SUCCESS;
}

/* The Mali's registers, at the address MwMt6789Open found. */
NTSTATUS MwMt6789MapGpu(MW_ADAPTER *A)
{
    if (A->Mt.GpuPa.QuadPart == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    A->Gpu.Regs = (volatile ULONG *)MmMapIoSpaceEx(A->Mt.GpuPa, MT_GPU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (A->Gpu.Regs == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    A->Gpu.RegsLength = MT_GPU_SIZE;
    return STATUS_SUCCESS;
}

static void DvfsStart(MW_ADAPTER *A);

/* PASSIVE_LEVEL. Acquire the SPM0 MFG lease before the display takeover,
 * without switching rails or reading GPU registers. A missing or invalid
 * power provider then leaves the firmware framebuffer with Basic Display. */
NTSTATUS MwMt6789PowerReady(MW_ADAPTER *A)
{
    MW_MT6789 *m = &A->Mt;
    NTSTATUS st = STATUS_SUCCESS;

    if (!m->Attached) {
        st = MtHostAttach(&m->Host, &m->Rec, m->MfgTopPa);
        m->Attached = NT_SUCCESS(st);
        if (m->Attached) {
            DvfsStart(A);
            if (m->CapSet)
                (void)MtHostSetCap(&m->Host, m->CapPercent);
        }
    }
    return st;
}

/* PASSIVE_LEVEL. The lease (once), then the power sequence. */
NTSTATUS MwMt6789GpuOn(MW_ADAPTER *A)
{
    MW_MT6789 *m = &A->Mt;
    NTSTATUS st;

    if (A->Gpu.Powered)
        return STATUS_SUCCESS;
    st = MwMt6789PowerReady(A);
    if (NT_SUCCESS(st))
        st = MtHostPowerOn(&m->Host);
    MwLog(A, L"Mt6789PowerOn", (ULONG)st);
    if (!NT_SUCCESS(st))
        return st;
    A->Gpu.Powered = TRUE;
    return STATUS_SUCCESS;
}

/* PASSIVE_LEVEL, with the GPU not ready (MkGpuStop) and its cores down:
 * its power domains, clocks and rails. */
NTSTATUS MwMt6789PowerDown(MW_ADAPTER *A)
{
    NTSTATUS st;

    if (!A->Gpu.Powered)
        return STATUS_SUCCESS;
    A->Gpu.Powered = FALSE;
    st = MtHostPowerOff(&A->Mt.Host);
    A->RailUv = 0;
    MwLog(A, L"Mt6789PowerOff", (ULONG)st);
    return st;
}

/* PASSIVE_LEVEL, with the GPU not ready (MkGpuStop): its cores, then its
 * power domains, clocks and rails. */
void MwMt6789GpuOff(MW_ADAPTER *A)
{
    if (!A->Gpu.Powered)
        return;
    (void)MkGpuCoresOff(&A->Gpu);
    (void)MwMt6789PowerDown(A);
}

/* SetPowerState on the adapter, PASSIVE_LEVEL. Leaving D0 the GPU goes off
 * (dxgkrnl has it idle by then); back in D0 it is powered and set up again
 * if it was up before and its power component is in F0 or work waits,
 * otherwise at the component's next F0 or the next submission
 * (fstate_calc.h, which does both). Its page tables
 * stay in memory throughout: VidMm's mappings meanwhile are written to
 * them, and the TLB is empty after the power-on. */
void MwMt6789Power(MW_ADAPTER *A, DEVICE_POWER_STATE State)
{
    MW_MT6789 *m = &A->Mt;

    MtRecPut(&m->Rec, MT_STEP_DSTATE, STATUS_SUCCESS, (ULONG)m->Dstate, (ULONG)State, A->GpuUp,
             A->Gpu.Powered);
    m->Dstate = State;
    MwFsDstate(A, State == PowerDeviceD0);
}

/* After the adapter's stop, and from RemoveDevice: the GPU off if it is
 * still on, the lease given back, the record's last write. Safe to repeat
 * and on an adapter that never started. */
void MwMt6789Close(MW_ADAPTER *A)
{
    MW_MT6789 *m = &A->Mt;

    if (!m->Opened)
        return;
    if (A->Gpu.Powered && A->Gpu.Regs != NULL) {
        MwCommandGpuStop(A);
        MwMt6789GpuOff(A);
    }
    if (m->Attached) {
        MtHostDetach(&m->Host);
        m->Attached = FALSE;
    }
    A->Gpu.Powered = FALSE;
    MtRecPut(&m->Rec, MT_STEP_STOP, STATUS_SUCCESS, A->JobsDone, A->JobsFailed, A->Gpu.Resets, 0);
    A->Gpu.Rec = NULL;
    A->Gpu.RecOwner = NULL;
    MtRecClose(&m->Rec);
    m->Opened = FALSE;
    m->FlipCapsRec = FALSE;
    m->FlipRefused = 0;
}

/* ---- the firmware framebuffer ---- */

static NTSTATUS EvalDfbi(MW_ADAPTER *A, ULONG Signature, ACPI_EVAL_OUTPUT_BUFFER *Out, ULONG OutSize)
{
    ACPI_EVAL_INPUT_BUFFER_COMPLEX in;

    RtlZeroMemory(&in, sizeof(in));
    in.Signature = Signature;
    in.MethodNameAsUlong = (ULONG)'IBFD';       /* "DFBI" */
    in.Size = 0;
    in.ArgumentCount = 0;
    RtlZeroMemory(Out, OutSize);
    return A->Dxgk.DxgkCbEvalAcpiMethod(A->Dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID, &in, sizeof(in), Out,
                                        OutSize);
}

/* GPU0's DFBI: the firmware's own account of the framebuffer it hands
 * over, read as the EDID is (display.c ReadEdid). */
static NTSTATUS ReadDfbi(MW_ADAPTER *A, MT_DFBI *D)
{
    const ULONG head = (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) +
                       (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
    const ULONG outSize = head + sizeof(MT_DFBI) + 64;
    ACPI_EVAL_OUTPUT_BUFFER *out;
    NTSTATUS st;

    RtlZeroMemory(D, sizeof(*D));
    out = (ACPI_EVAL_OUTPUT_BUFFER *)ExAllocatePool2(POOL_FLAG_PAGED, outSize, MW_TAG);
    if (out == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
#ifdef DXGK_ACPI_PASS_ARGS_TO_CHILDREN
    st = EvalDfbi(A, DXGK_ACPI_PASS_ARGS_TO_CHILDREN, out, outSize);
    if (!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_NOT_FOUND)
#endif
        st = EvalDfbi(A, ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE, out, outSize);
    if (NT_SUCCESS(st)) {
        if (out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
            !MtAcpiBufferBounds(out->Length, out->Count, out->Argument[0].Type,
                                out->Argument[0].DataLength, outSize, head, ACPI_METHOD_ARGUMENT_BUFFER,
                                sizeof(MT_DFBI), sizeof(MT_DFBI)))
            st = STATUS_INVALID_PARAMETER;
        else
            RtlCopyMemory(D, out->Argument[0].Data, sizeof(*D));
    }
    ExFreePoolWithTag(out, MW_TAG);
    return st;
}

/* Right after DxgkCbAcquirePostDisplayOwnership, PASSIVE_LEVEL: what
 * dxgkrnl handed over, recorded as it came; its format as the driver takes
 * it (MtFbFormat); and DFBI against it. A disagreement is recorded and
 * changes nothing: dxgkrnl's values are the ones used. */
void MwMt6789Display(MW_ADAPTER *A, NTSTATUS PostStatus)
{
    MW_MT6789 *m = &A->Mt;
    const DXGK_DISPLAY_INFORMATION *f = &A->Fb;
    ULONG reported = (ULONG)f->ColorFormat, use;
    ULONG64 pa = (ULONG64)f->PhysicAddress.QuadPart;
    MT_DFBI d;
    NTSTATUS st;
    ULONG diff;

    MtRecPut(&m->Rec, MT_STEP_POST_DISPLAY, PostStatus, f->Width, f->Height, f->Pitch, reported);
    use = NT_SUCCESS(PostStatus) ? MtFbFormat(reported, f->Width, f->Pitch) : 0;
    MtRecPut(&m->Rec, MT_STEP_POST_FB, use != 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED, (ULONG)pa,
             (ULONG)(pa >> 32), use, f->TargetId);
    m->PostFormat = reported;
    if (use != 0 && use != reported) {
        A->Fb.ColorFormat = (D3DDDIFORMAT)use;
        MwLog(A, L"FbFormatReported", reported);
    }

    st = ReadDfbi(A, &d);
    if (NT_SUCCESS(st) && !MtDfbiValid(&d))
        st = STATUS_INVALID_PARAMETER;
    MtRecPut(&m->Rec, MT_STEP_DFBI, st, d.Width << 16 | (d.Height & 0xFFFF), d.Pitch, (ULONG)d.Base,
             (ULONG)(d.Base >> 32));
    MwLog(A, L"Dfbi", (ULONG)st);
    if (!NT_SUCCESS(st) || !NT_SUCCESS(PostStatus))
        return;
    diff = MtFbCompare(&d, pa, f->Width, f->Height, f->Pitch, reported);
    MtRecPut(&m->Rec, MT_STEP_DFBI_FB, diff == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL, diff,
             (ULONG)d.RegionSize, d.Ready | d.Revision << 8 | d.Format << 16, (ULONG)(d.RegionSize >> 32));
    MwLog(A, L"DfbiDiff", diff);
}

/* StopDeviceAndReleasePostDisplayOwnership: the format as dxgkrnl gave it. */
void MwMt6789DisplayBack(MW_ADAPTER *A, PDXGK_DISPLAY_INFORMATION Info)
{
    if (A->Mt.PostFormat != 0)
        Info->ColorFormat = (D3DDDIFORMAT)A->Mt.PostFormat;
}

/* ---- the clock, for Task Manager and the perf escape ---- */

/* The operating point while the GPU is on, else 0. Raw: MFGPLL_CON1 as the
 * power sequence or the last change left it. Any IRQL; no register is
 * read. */
ULONG MwMt6789GpuHz(MW_ADAPTER *A, PULONG Raw)
{
    const MT_POWER *p = &A->Mt.Host.Power;
    const MT_OPP *o = &MtOpp[p->Opp < MT_OPP_COUNT ? p->Opp : MT_OPP_FIXED];
    BOOLEAN on = A->Mt.Attached && p->On;

    if (Raw != NULL)
        *Raw = on ? MtPllCon1(o->Khz, o->Posdiv) : 0;
    return on ? p->Hz : 0;
}

/* DVFS's fastest row while it runs, else the fixed point. */
ULONG MwMt6789MaxHz(MW_ADAPTER *A)
{
    const MT_HOST *h = &A->Mt.Host;
    ULONG row = A->Mt.Attached && h->DvfsStarted && h->Dvfs.Mode == MT_DVFS_ON ? h->Dvfs.Top : MT_OPP_FIXED;

    return MtOpp[row < MT_OPP_COUNT ? row : MT_OPP_FIXED].Khz * 1000u;
}

/* VGPU while the GPU is on, else 0. Any IRQL. */
ULONG MwMt6789RailUv(MW_ADAPTER *A)
{
    const MT_POWER *p = &A->Mt.Host.Power;

    return A->Mt.Attached && p->On ? MtOpp[p->Opp < MT_OPP_COUNT ? p->Opp : MT_OPP_FIXED].VgpuUv : 0;
}

/* ---- DVFS (docs/MT6789-POWER.md) ---- */

static NTSTATUS EvalDvin(MW_ADAPTER *A, ULONG Signature, ACPI_EVAL_OUTPUT_BUFFER *Out, ULONG OutSize)
{
    ACPI_EVAL_INPUT_BUFFER_COMPLEX in;

    RtlZeroMemory(&in, sizeof(in));
    in.Signature = Signature;
    in.MethodNameAsUlong = (ULONG)'NIVD';       /* "DVIN" */
    in.Size = 0;
    in.ArgumentCount = 0;
    RtlZeroMemory(Out, OutSize);
    return A->Dxgk.DxgkCbEvalAcpiMethod(A->Dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID, &in, sizeof(in), Out,
                                        OutSize);
}

/* PASSIVE_LEVEL, once a start, the lease just taken: DVFS from GPU0's
 * DVIN, LK's devinfo as the firmware republishes it (mt6789.h,
 * MT_DEVINFO_SEGMENT), read as DFBI is. Whatever DVIN does, DVFS starts:
 * without a segment from the fastest row an MT6789 has. */
static void DvfsStart(MW_ADAPTER *A)
{
    const ULONG head = (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) +
                       (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
    const ULONG outSize = head + 4u + 4u * MT_DEVINFO_MAX;
    ACPI_EVAL_OUTPUT_BUFFER *out;
    const UCHAR *buf = NULL;
    ULONG len = 0;
    NTSTATUS st;

    out = (ACPI_EVAL_OUTPUT_BUFFER *)ExAllocatePool2(POOL_FLAG_PAGED, outSize, MW_TAG);
    if (out == NULL) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
#ifdef DXGK_ACPI_PASS_ARGS_TO_CHILDREN
        st = EvalDvin(A, DXGK_ACPI_PASS_ARGS_TO_CHILDREN, out, outSize);
        if (!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_NOT_FOUND)
#endif
            st = EvalDvin(A, ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE, out, outSize);
        if (NT_SUCCESS(st)) {
            if (out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
                !MtAcpiBufferBounds(out->Length, out->Count, out->Argument[0].Type,
                                    out->Argument[0].DataLength, outSize, head, ACPI_METHOD_ARGUMENT_BUFFER,
                                    0, 4u + 4u * MT_DEVINFO_MAX)) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                buf = out->Argument[0].Data;
                len = out->Argument[0].DataLength;
            }
        }
    }
    MtHostDvfsStart(&A->Mt.Host, MwSetting(A, MT_DVFS_VALUE, MT_DVFS_OFF),
                    MwSetting(A, MT_DVFS_TOP_VALUE, MT_OPP_COUNT), st, buf, len);
    if (out != NULL)
        ExFreePoolWithTag(out, MW_TAG);
}

/* The job path, inside the interrupt's lock: a chain started (Run) or
 * ended, at Tick (MwTick). The governor's busy time. */
void MwMt6789Load(MW_ADAPTER *A, BOOLEAN Run, ULONG64 Tick)
{
    if (Run)
        MtLoadRun(&A->Mt.Host.Load, Tick);
    else
        MtLoadIdle(&A->Mt.Host.Load, Tick);
}

/* After work was queued for the GPU, DISPATCH_LEVEL or below: the
 * governor's timer again if it stopped at idle. */
void MwMt6789Work(MW_ADAPTER *A)
{
    if (A->Mt.Attached)
        MtHostDvfsWake(&A->Mt.Host);
}

/* set_opp, PASSIVE_LEVEL: row Level of the stock table (MtHostSetOpp). */
NTSTATUS MwMt6789SetOpp(MW_ADAPTER *A, ULONG Level)
{
    return A->Mt.Attached ? MtHostSetOpp(&A->Mt.Host, Level) : STATUS_DEVICE_NOT_READY;
}

/* current_opp, any IRQL: the row the GPU runs at, or starts at. */
ULONG MwMt6789CurrentOpp(MW_ADAPTER *A)
{
    return A->Mt.Attached ? MtHostCurrentOpp(&A->Mt.Host) : MT_OPP_FIXED;
}

/* cap, PASSIVE_LEVEL: Windows' passive cooling percentage for the GPU
 * (100 none), as the panel's brightness cap takes it. Kept for the first
 * power-on if the lease is not there yet. */
NTSTATUS MwMt6789GpuCap(MW_ADAPTER *A, ULONG Percent)
{
    MW_MT6789 *m = &A->Mt;

    m->CapPercent = Percent > 100 ? 100u : Percent;
    m->CapSet = TRUE;
    return m->Attached ? MtHostSetCap(&m->Host, m->CapPercent) : STATUS_SUCCESS;
}

/* The GPU's timestamp against the generic timer (command.c's probe):
 * whether DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY = CNTFRQ_EL0 holds
 * on this SoC, judged by MtGpuTimeCheck, and where the timestamp stands
 * against CNTVCT_EL0 and the performance counter. */
void MwMt6789GpuTime(MW_ADAPTER *A)
{
    MW_GPU_TIME t;
    LONG lag;

    MwGpuTimeProbe(A, &t);
    if (!t.Done) {
        MwMt6789Rec(A, MT_STEP_GPU_TIME, STATUS_DEVICE_NOT_READY, (ULONG)t.CntFrq, 0, 0, 0);
        return;
    }
    lag = t.GapLag > (LONG64)0x7FFFFFFF ? 0x7FFFFFFF
        : t.GapLag < -(LONG64)0x80000000 ? (LONG)(-0x7FFFFFFF - 1) : (LONG)t.GapLag;
    MwMt6789Rec(A, MT_STEP_GPU_TIME, MtGpuTimeCheck(t.Running, t.GpuWindow, t.CntWindow, t.GapLag, t.CntGap),
                (ULONG)t.CntFrq, (ULONG)t.GpuWindow, (ULONG)t.CntWindow, (ULONG)lag);
    MwMt6789Rec(A, MT_STEP_GPU_TIME_BASE, STATUS_SUCCESS, (ULONG)t.Offset, (ULONG)((ULONG64)t.Offset >> 32),
                (ULONG)t.QpcFrq, (ULONG)t.CntGap);
}

#endif /* MALI_SOC_MT6789 */
