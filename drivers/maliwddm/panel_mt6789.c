// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789's panel for maliwddm (Teclast T70 Pro): Windows' brightness
 * control, a cap on it for thermal management, and the panel off and on
 * with the display. The arithmetic and the sequences are panel_calc.c;
 * this file gives them GPU0's resources and Windows' calls.
 *
 * Brightness. DXGK_BRIGHTNESS_INTERFACE_2 (and 1) for the one child, an
 * internal panel (display.c): levels 0 to 100 in percent, mapped through
 * the stock curve to DISP_PWM0's high width, ramped over about 120 ms
 * unless Windows turns smoothing off. DISP_PWM0 is GPU0's memory range at
 * 0x1100E000, taken by its address and touched only once GPU0's BLRD says
 * that its clock runs; its divider and period stay as the firmware left them
 * (panel_calc.h PnlPwmIdentify). Upstream's RK3576 backlight (backlight.c)
 * finds nothing here.
 *
 * The cap. GUID_THERMAL_COOLING_INTERFACE, answered for the adapter
 * (DeviceUid DISPLAY_ADAPTER_HW_ID): the ACPI thermal zone that lists GPU0
 * in its _TZD calls PassiveCooling with a percentage, and the backlight is
 * held at that share of the stock maximum, as the stock backlight cooler
 * (backlight_cooling.c, setMaxBrightness) does. 0 % still leaves the lowest
 * level lit.
 *
 * Off and on. SetPowerState on the child: off when Windows turns the
 * display off (idle, the power button, the lid, Modern Standby), on when it
 * turns it on. How far an off goes is the setting PanelOffLevel (1 by
 * default): 0 DISP_PWM0 only, 1 also edp_en and bl_power, 2 also the DSI
 * link and the panel's and bridge's rails. Less is done when GPU0 lacks the
 * GpioIo connections or the DSI link does not stream.
 *
 * The pins are GPU0's GpioIo connection resources, each opened through the
 * resource hub (\Device\RESOURCE_HUB\<id>) with ZwCreateFile and written
 * with IOCTL_GPIO_WRITE_PINS: the GPIO controller stays Mu-Silicium's
 * MtkGpio's. Which connection is which pin is said by GPU0's PNLG, a buffer
 * of the pin numbers in the order of the GpioIo resources. A connection is
 * opened only when first needed, and the rails' only once the backlight is
 * off: connecting an output makes the pad an input for a moment
 * (MtkGpio), which nobody should see. The bridge's I2C connection, if GPU0
 * has one, is read for its chip number and firmware version, nothing else:
 * the stock driver writes nothing to it to turn the panel off or on.
 *
 * Every sequence goes to the record (docs/MT6789-RECORD.md, steps 0x80 on).
 */
#include <ntifs.h>
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

#include "mtdisp.h"
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>
#include <spb.h>
#include <poclass.h>

#define PN_MAP_BYTES            0x1000u
#define PN_RAMP_TICKS           8u
#define PN_TICK_100NS           (-150000LL)     /* 15 ms */
#define PN_LEVELS               101u            /* 0 to 100 */
#define PN_BRIDGE_ADDR_REG      0xFFu           /* the GSV1173's DDC-style window */
#define PN_BRIDGE_CHIP          0x3Cu
#define PN_BRIDGE_VERSION       0x3Eu
#define PN_BRIDGE_TRIES         5u              /* it6151_i2c_read_bytes: 5, 2 ms apart */
#define PN_IO_MS                50u             /* a GPIO write or an I2C sequence, then cancelled */

C_ASSERT(PNL_ACTION_NONE == PowerActionNone && PNL_ACTION_HIBERNATE == PowerActionHibernate);

/* GUID_DEVINTERFACE_BRIGHTNESS and _2 (dispmprt.h), GUID_THERMAL_COOLING_
 * INTERFACE (poclass.h), kept here as backlight.c keeps its copies. */
static const GUID PnGuidBrightness1 = { 0xFDE5BBA4, 0xB3F9, 0x46FB, { 0xBD, 0xAA, 0x07, 0x28, 0xCE, 0x31, 0x00, 0xB4 } };
static const GUID PnGuidBrightness2 = { 0x148A3C98, 0x0ECD, 0x465A, { 0xB6, 0x34, 0xB0, 0x5F, 0x19, 0x5F, 0x77, 0x39 } };
static const GUID PnGuidThermal = { 0xECBE47A8, 0xC498, 0x4BB9, { 0xBD, 0x70, 0xE8, 0x67, 0xE0, 0x94, 0x0D, 0x22 } };

static __inline MW_PANEL *Pn(MW_ADAPTER *A)
{
    return &A->Mt.Panel;
}

static void Rec(MW_ADAPTER *A, ULONG Step, NTSTATUS St, ULONG V0, ULONG V1, ULONG V2, ULONG V3)
{
    MwMt6789Rec(A, Step, St, V0, V1, V2, V3);
}

/* ---- registers ---- */

static ULONG PwmRd(void *Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Pn((MW_ADAPTER *)Ctx)->PwmVa + Off));
}

static void PwmWr(void *Ctx, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Pn((MW_ADAPTER *)Ctx)->PwmVa + Off), V);
}

/* DSI0 without its clock reads as nothing there, which panel_calc.c takes
 * for a link it cannot use, and takes no write. */
static ULONG DsiRd(void *Ctx, ULONG Off)
{
    if (!MtdDsiClocked((MW_ADAPTER *)Ctx))
        return ~0u;
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Pn((MW_ADAPTER *)Ctx)->DsiVa + Off));
}

static void DsiWr(void *Ctx, ULONG Off, ULONG V)
{
    if (MtdDsiClocked((MW_ADAPTER *)Ctx))
        WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Pn((MW_ADAPTER *)Ctx)->DsiVa + Off), V);
}

/* ---- the backlight: DISP_PWM0, under Lock ---- */

/* Rd NULL: GPU0 has no DISP_PWM0, or its clock did not run at the start. */
static PNL_REGS PwmRegs(MW_ADAPTER *A)
{
    PNL_REGS r = { A, Pn(A)->PwmVa != NULL ? PwmRd : NULL, PwmWr };
    return r;
}

/* High written, committed, read back; the first read-back that differs is
 * kept for PwmCheck. Any IRQL up to DISPATCH_LEVEL, Lock held. */
static void PwmSetLocked(MW_ADAPTER *A, ULONG High)
{
    MW_PANEL *p = Pn(A);
    PNL_REGS r = PwmRegs(A);
    ULONG con1;

    if (r.Rd == NULL || (High == p->High && p->PwmLive))
        return;
    con1 = PnlPwmWrite(&r, &p->Pwm, High);
    p->High = High;
    p->PwmLive = TRUE;
    if (High != 0 && PNL_HIGH(con1) != High && p->BadState == 0) {
        p->BadState = 1;
        p->BadHigh = High;
        p->BadCon1 = con1;
    }
}

/* A read-back that differed, recorded once: PASSIVE_LEVEL, as the record
 * goes to the registry on a failure. */
static void PwmCheck(MW_ADAPTER *A)
{
    MW_PANEL *p = Pn(A);

    if (p->BadState == 1) {
        p->BadState = 2;
        Rec(A, MT_STEP_PANEL_LEVEL, STATUS_DEVICE_HARDWARE_ERROR, p->Level, p->Cap, p->BadHigh, p->BadCon1);
    }
}

static ULONG TargetHigh(MW_PANEL *P)
{
    return PnlHighFor(&P->Pwm, P->Level, P->Cap);
}

static VOID RampDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_PANEL *p = Pn(a);
    KIRQL irql;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    KeAcquireSpinLock(&p->Lock, &irql);
    if (!p->Dark && !p->PwmPaused && p->Tick < PN_RAMP_TICKS) {
        LONG64 from = p->From, to = p->Target;
        p->Tick++;
        PwmSetLocked(a, (ULONG)(from + (to - from) * p->Tick / PN_RAMP_TICKS));
        if (p->Tick < PN_RAMP_TICKS) {
            LARGE_INTEGER due;
            due.QuadPart = PN_TICK_100NS;
            KeSetTimer(&p->Timer, due, &p->Dpc);
        }
    }
    KeReleaseSpinLock(&p->Lock, irql);
}

/* To High, at once or over a ramp. Lock held. */
static void GoLocked(MW_ADAPTER *A, ULONG High, BOOLEAN Smooth)
{
    MW_PANEL *p = Pn(A);
    LARGE_INTEGER due;

    p->Target = High;
    if (!Smooth || High == p->High || p->High == 0) {
        KeCancelTimer(&p->Timer);
        p->Tick = PN_RAMP_TICKS;
        PwmSetLocked(A, High);
        return;
    }
    p->From = p->High;
    p->Tick = 0;
    p->Ramps++;
    due.QuadPart = PN_TICK_100NS;
    KeSetTimer(&p->Timer, due, &p->Dpc);
}

/* PNL_IO Backlight: the level Windows set (under the cap), or off. */
static void IoBacklight(void *Ctx, BOOLEAN On)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    MW_PANEL *p = Pn(a);
    KIRQL irql;

    KeAcquireSpinLock(&p->Lock, &irql);
    p->Dark = !On;
    GoLocked(a, On ? TargetHigh(p) : 0, FALSE);
    KeReleaseSpinLock(&p->Lock, irql);
    PwmCheck(a);
    if (On)
        p->RecLevel = TRUE;
}

/* ---- the connections ---- */

/* Through the resource hub (\Device\RESOURCE_HUB\<id>), the handle kept:
 * closing it closes the connection. */
static NTSTATUS ConnOpen(MW_CONN *C, LARGE_INTEGER Id, ACCESS_MASK Access)
{
    WCHAR buf[RESOURCE_HUB_PATH_SIZE / sizeof(WCHAR)];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;

    RtlZeroMemory(C, sizeof(*C));
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, Id.LowPart, (ULONG)Id.HighPart);
    if (!NT_SUCCESS(st))
        return st;
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&C->Handle, Access | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        C->Handle = NULL;
        return st;
    }
    st = ObReferenceObjectByHandle(C->Handle, 0, *IoFileObjectType, KernelMode, (PVOID *)&C->File, NULL);
    if (!NT_SUCCESS(st)) {
        ZwClose(C->Handle);
        C->Handle = NULL;
        return st;
    }
    C->Dev = IoGetRelatedDeviceObject(C->File);
    return STATUS_SUCCESS;
}

static void ConnClose(MW_CONN *C)
{
    if (C->Handle == NULL)
        return;
    ObDereferenceObject(C->File);
    ZwClose(C->Handle);
    RtlZeroMemory(C, sizeof(*C));
}

/* One IOCTL on the connection's file object, given TimeoutMs, then
 * cancelled. PASSIVE_LEVEL. */
static NTSTATUS ConnIoctl(MW_CONN *C, ULONG Code, PVOID In, ULONG InLen, PVOID Out, ULONG OutLen, ULONG TimeoutMs,
                          ULONG_PTR *Info)
{
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER t;
    KEVENT ev;
    PIRP irp;
    NTSTATUS st;

    *Info = 0;
    if (C->Handle == NULL)
        return STATUS_INVALID_HANDLE;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    iosb.Status = STATUS_SUCCESS;
    iosb.Information = 0;
    irp = IoBuildDeviceIoControlRequest(Code, C->Dev, In, InLen, Out, OutLen, FALSE, &ev, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->FileObject = C->File;
    st = IoCallDriver(C->Dev, irp);
    if (st == STATUS_PENDING) {
        t.QuadPart = -(LONGLONG)TimeoutMs * 10000;
        if (KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, &t) == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            *Info = iosb.Information;
            return STATUS_IO_TIMEOUT;
        }
        st = iosb.Status;
    }
    *Info = iosb.Information;
    return st;
}

#include "panel_gpio.h"

/* PNL_IO GpioWr: one pin, one bit (IOCTL_GPIO_WRITE_PINS). */
static NTSTATUS IoGpioWr(void *Ctx, ULONG Role, ULONG Level)
{
    MW_PANEL *p = Pn((MW_ADAPTER *)Ctx);
    UCHAR in = Level ? 1 : 0, out = 0;
    ULONG_PTR info;

    if (Role >= PNL_ROLES)
        return STATUS_INVALID_PARAMETER;
    return ConnIoctl(&p->Gpio[Role], IOCTL_GPIO_WRITE_PINS, &in, sizeof(in), &out, sizeof(out), PN_IO_MS, &info);
}

static void IoSleepMs(void *Ctx, ULONG Ms)
{
    LARGE_INTEGER d;
    UNREFERENCED_PARAMETER(Ctx);
    d.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

static ULONG IoNowMs(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    return (ULONG)(KeQueryInterruptTime() / 10000);
}

static void IoRec(void *Ctx, ULONG Step, NTSTATUS St, ULONG V0, ULONG V1, ULONG V2, ULONG V3)
{
    MwMt6789Rec((MW_ADAPTER *)Ctx, Step, St, V0, V1, V2, V3);
}

/* ---- the bridge ---- */

/* get_edpic_info: {0xFF, Off} written, two bytes read, big-endian. */
static NTSTATUS BridgeRead(MW_PANEL *P, UCHAR Off, USHORT *Value)
{
    SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
    UCHAR wr[2], rd[2] = { 0, 0 };
    ULONG_PTR info;
    NTSTATUS st;

    wr[0] = PN_BRIDGE_ADDR_REG;
    wr[1] = Off;
    RtlZeroMemory(&seq, sizeof(seq));
    SPB_TRANSFER_LIST_INIT(&seq.List, 2);
    seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, wr, sizeof(wr));
    seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, rd, sizeof(rd));
    st = ConnIoctl(&P->I2c, IOCTL_SPB_EXECUTE_SEQUENCE, &seq, sizeof(seq), NULL, 0, PN_IO_MS, &info);
    /* A NACK part way still succeeds, with fewer bytes. */
    if (NT_SUCCESS(st) && info != sizeof(wr) + sizeof(rd))
        st = STATUS_DEVICE_NOT_CONNECTED;
    *Value = (USHORT)(rd[0] << 8 | rd[1]);
    return st;
}

/* The chip number and firmware version, recorded (When: 0 at the start, 1
 * after an on, with the bridge out of reset 500 ms). Nothing when GPU0 has
 * no I2C connection. PASSIVE_LEVEL. */
static void BridgeCheck(MW_ADAPTER *A, ULONG When)
{
    MW_PANEL *p = Pn(A);
    USHORT chip = 0, version = 0;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG tries = 0;

    if (!p->I2cHave)
        return;
    if (p->I2c.Handle == NULL)
        st = ConnOpen(&p->I2c, p->I2cId, GENERIC_READ | GENERIC_WRITE);
    while (NT_SUCCESS(st) && tries < PN_BRIDGE_TRIES) {
        tries++;
        st = BridgeRead(p, PN_BRIDGE_CHIP, &chip);
        if (NT_SUCCESS(st))
            st = BridgeRead(p, PN_BRIDGE_VERSION, &version);
        if (NT_SUCCESS(st))
            break;
        if (tries < PN_BRIDGE_TRIES) {
            IoSleepMs(NULL, 2);
            st = STATUS_SUCCESS;
        }
    }
    Rec(A, MT_STEP_PANEL_BRIDGE, st, chip, version, tries, When);
}

/* ---- the brightness interface (PASSIVE_LEVEL) ---- */

static VOID PnReference(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

/* As _BCL: the level the firmware started with, as both the AC and the DC
 * default, then the levels, every percent if the buffer takes them, spread
 * evenly from 0 to 100 if not. */
static NTSTATUS PnGetPossible(PVOID Context, ULONG BufferSize, PUCHAR LevelCount, PUCHAR Levels)
{
    MW_PANEL *p = Pn((MW_ADAPTER *)Context);
    ULONG m, n = 0;

    if (BufferSize < 2 + 2)
        return STATUS_BUFFER_TOO_SMALL;
    m = BufferSize - 2 < PN_LEVELS ? BufferSize - 2 : PN_LEVELS;
    Levels[n++] = (UCHAR)p->FwLevel;
    Levels[n++] = (UCHAR)p->FwLevel;
    for (ULONG i = 0; i < m; i++)
        Levels[n++] = (UCHAR)(i * 100 / (m - 1));
    *LevelCount = (UCHAR)n;
    return STATUS_SUCCESS;
}

static NTSTATUS PnSet(PVOID Context, UCHAR Brightness)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_PANEL *p = Pn(a);
    BOOLEAN rec;
    KIRQL irql;

    if (p->PwmVa == NULL)
        return STATUS_DEVICE_NOT_READY;
    KeAcquireSpinLock(&p->Lock, &irql);
    p->Level = Brightness > 100 ? 100 : Brightness;
    p->Sets++;
    /* Remember the level while the panel is dark or the adapter is away. */
    if (!p->Dark && !p->PwmPaused)
        GoLocked(a, TargetHigh(p), p->Smooth);
    KeReleaseSpinLock(&p->Lock, irql);
    PwmCheck(a);
    /* The first level after the start and after each on, not every step of
     * a slider. */
    rec = p->RecLevel;
    p->RecLevel = FALSE;
    if (rec)
        Rec(a, MT_STEP_PANEL_LEVEL, STATUS_SUCCESS, p->Level, p->Cap, TargetHigh(p), p->Dark);
    return STATUS_SUCCESS;
}

static NTSTATUS PnGet(PVOID Context, PUCHAR Brightness)
{
    *Brightness = (UCHAR)Pn((MW_ADAPTER *)Context)->Level;
    return STATUS_SUCCESS;
}

static NTSTATUS PnGetCaps(PVOID Context, DXGK_BRIGHTNESS_CAPS *Caps)
{
    UNREFERENCED_PARAMETER(Context);
    Caps->Value = 0;
    Caps->SmoothBrightness = 1;     /* GoLocked ramps */
    return STATUS_SUCCESS;
}

static NTSTATUS PnSetState(PVOID Context, DXGK_BRIGHTNESS_STATE *State)
{
    Pn((MW_ADAPTER *)Context)->Smooth = State->SmoothBrightness != 0;
    return STATUS_SUCCESS;
}

/* Content-adaptive backlight is not offered (no AdaptiveBrightness cap). */
static NTSTATUS PnSetOptimization(PVOID Context, DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Level);
    return STATUS_SUCCESS;
}

/* The level set, and the level shown under the cap. */
static NTSTATUS PnGetReduction(PVOID Context, DXGK_BACKLIGHT_INFO *Info)
{
    MW_PANEL *p = Pn((MW_ADAPTER *)Context);
    ULONG shown = PnlPercentOf(&p->Pwm, TargetHigh(p));

    Info->BacklightUsersetting = (USHORT)(p->Level * 0xFFFF / 100);
    Info->BacklightEffective = (USHORT)((shown < p->Level ? shown : p->Level) * 0xFFFF / 100);
    for (ULONG i = 0; i < 256; i++) {
        USHORT g = (USHORT)(i * 0x101);
        Info->GammaRamp.Red[i] = g;
        Info->GammaRamp.Green[i] = g;
        Info->GammaRamp.Blue[i] = g;
    }
    return STATUS_SUCCESS;
}

/* ---- the thermal cap (PASSIVE_LEVEL) ---- */

static VOID PnPassiveCooling(PVOID Context, ULONG Percentage)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_PANEL *p = Pn(a);
    ULONG was;
    KIRQL irql;

    if (Percentage > 100)
        Percentage = 100;
    KeAcquireSpinLock(&p->Lock, &irql);
    was = p->Cap;
    p->Cap = Percentage;
    if (!p->Dark && !p->PwmPaused && Percentage != was)
        GoLocked(a, TargetHigh(p), p->Smooth);
    KeReleaseSpinLock(&p->Lock, irql);
    PwmCheck(a);
    if (Percentage != was)
        Rec(a, MT_STEP_PANEL_CAP, STATUS_SUCCESS, Percentage, was, p->Level, TargetHigh(p));
}

NTSTATUS MwPanelQueryInterface(MW_ADAPTER *A, PQUERY_INTERFACE Qi)
{
    MW_PANEL *p = Pn(A);

    if (!p->Started || Qi->InterfaceType == NULL || Qi->Interface == NULL)
        return STATUS_NOT_SUPPORTED;

    if (RtlCompareMemory(Qi->InterfaceType, &PnGuidThermal, sizeof(GUID)) == sizeof(GUID)) {
        THERMAL_COOLING_INTERFACE *t = (THERMAL_COOLING_INTERFACE *)Qi->Interface;
        /* The adapter's only: a child's is its monitor's. */
        if (Qi->DeviceUid != DISPLAY_ADAPTER_HW_ID || p->PwmVa == NULL ||
            Qi->Version < THERMAL_COOLING_INTERFACE_VERSION || Qi->Size < sizeof(*t))
            return STATUS_NOT_SUPPORTED;
        RtlZeroMemory(t, sizeof(*t));
        t->Size = sizeof(*t);
        t->Version = THERMAL_COOLING_INTERFACE_VERSION;
        t->Context = A;
        t->InterfaceReference = PnReference;
        t->InterfaceDereference = PnReference;
        t->Flags = 0;
        t->ActiveCooling = NULL;
        t->PassiveCooling = PnPassiveCooling;
        MwLog(A, L"PanelThermalInterface", 1);
        return STATUS_SUCCESS;
    }
    if (p->PwmVa == NULL)
        return STATUS_NOT_SUPPORTED;
    if (RtlCompareMemory(Qi->InterfaceType, &PnGuidBrightness2, sizeof(GUID)) == sizeof(GUID)) {
        DXGK_BRIGHTNESS_INTERFACE_2 *b = (DXGK_BRIGHTNESS_INTERFACE_2 *)Qi->Interface;
        if (Qi->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_2 || Qi->Size < sizeof(*b))
            return STATUS_NOT_SUPPORTED;
        RtlZeroMemory(b, sizeof(*b));
        b->Size = sizeof(*b);
        b->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
        b->Context = A;
        b->InterfaceReference = PnReference;
        b->InterfaceDereference = PnReference;
        b->GetPossibleBrightness = PnGetPossible;
        b->SetBrightness = PnSet;
        b->GetBrightness = PnGet;
        b->GetBrightnessCaps = PnGetCaps;
        b->SetBrightnessState = PnSetState;
        b->SetBacklightOptimization = PnSetOptimization;
        b->GetBacklightReduction = PnGetReduction;
        MwLog(A, L"PanelBrightnessInterface", 2);
        return STATUS_SUCCESS;
    }
    if (RtlCompareMemory(Qi->InterfaceType, &PnGuidBrightness1, sizeof(GUID)) == sizeof(GUID)) {
        DXGK_BRIGHTNESS_INTERFACE *b = (DXGK_BRIGHTNESS_INTERFACE *)Qi->Interface;
        if (Qi->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_1 || Qi->Size < sizeof(*b))
            return STATUS_NOT_SUPPORTED;
        RtlZeroMemory(b, sizeof(*b));
        b->Size = sizeof(*b);
        b->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        b->Context = A;
        b->InterfaceReference = PnReference;
        b->InterfaceDereference = PnReference;
        b->GetPossibleBrightness = PnGetPossible;
        b->SetBrightness = PnSet;
        b->GetBrightness = PnGet;
        MwLog(A, L"PanelBrightnessInterface", 1);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

/* ---- GPU0's methods (PASSIVE_LEVEL) ---- */

#define PN_ACPI_HEAD    ((ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) + \
                         (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data))
#define PN_ACPI_BYTES   64u

typedef union _PN_ACPI_OUT {
    ACPI_EVAL_OUTPUT_BUFFER Out;
    UCHAR Bytes[PN_ACPI_HEAD + PN_ACPI_BYTES];
} PN_ACPI_OUT;

/* As mt6789.c evaluates DFBI. */
static NTSTATUS EvalAs(MW_ADAPTER *A, ULONG Name, ULONG Signature, PN_ACPI_OUT *O)
{
    ACPI_EVAL_INPUT_BUFFER_COMPLEX in;

    RtlZeroMemory(&in, sizeof(in));
    in.Signature = Signature;
    in.MethodNameAsUlong = Name;
    RtlZeroMemory(O, sizeof(*O));
    return A->Dxgk.DxgkCbEvalAcpiMethod(A->Dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID, &in, sizeof(in), &O->Out,
                                        sizeof(*O));
}

/* The method Name, which takes nothing and returns one value of Type, Min to
 * Max bytes long. */
static NTSTATUS Eval(MW_ADAPTER *A, ULONG Name, USHORT Type, ULONG Min, ULONG Max, PN_ACPI_OUT *O)
{
    const ACPI_METHOD_ARGUMENT *v = &O->Out.Argument[0];
    NTSTATUS st;

#ifdef DXGK_ACPI_PASS_ARGS_TO_CHILDREN
    st = EvalAs(A, Name, DXGK_ACPI_PASS_ARGS_TO_CHILDREN, O);
    if (!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_NOT_FOUND)
#endif
        st = EvalAs(A, Name, ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE, O);
    if (NT_SUCCESS(st) && (O->Out.Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        !MtAcpiBufferBounds(O->Out.Length, O->Out.Count, v->Type, v->DataLength, sizeof(*O), PN_ACPI_HEAD, Type,
                            Min, Max)))
        st = STATUS_INVALID_PARAMETER;
    return st;
}

/* PNLG: one byte per GpioIo resource, its pin number. */
static NTSTATUS ReadPnlg(MW_ADAPTER *A, UCHAR *Pins, ULONG Max, ULONG *Count)
{
    PN_ACPI_OUT o;
    NTSTATUS st = Eval(A, (ULONG)'GLNP', ACPI_METHOD_ARGUMENT_BUFFER, PNL_ROLES, min(Max, PN_ACPI_BYTES), &o);

    *Count = NT_SUCCESS(st) ? o.Out.Argument[0].DataLength : 0;
    RtlCopyMemory(Pins, o.Out.Argument[0].Data, *Count);
    return st;
}

/* BLRD: 1 while the firmware's display is valid and DISP_PWM0's mux and
 * gates pass a clock. Without one the block does not answer. */
static NTSTATUS PwmClocked(MW_ADAPTER *A)
{
    PN_ACPI_OUT o;
    NTSTATUS st = Eval(A, (ULONG)'DRLB', ACPI_METHOD_ARGUMENT_INTEGER, sizeof(ULONG), sizeof(ULONG64), &o);

    return !NT_SUCCESS(st) ? st : o.Out.Argument[0].Argument == 1 ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

/* PNL_IO PwmBack. */
static BOOLEAN IoPwmBack(void *Ctx)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Ctx;
    MW_PANEL *p = Pn(a);
    ULONG en = 0, con0 = 0, con1 = 0;
    NTSTATUS st;
    KIRQL irql;

    if (p->PwmVa == NULL)
        return TRUE;
    st = PwmClocked(a);
    if (NT_SUCCESS(st)) {
        Rec(a, MT_STEP_BEGIN | MT_STEP_PANEL_PWM, STATUS_PENDING, 0, 0, 0, 0);
        KeAcquireSpinLock(&p->Lock, &irql);
        en = PwmRd(a, PNL_PWM_EN);
        con0 = PwmRd(a, PNL_PWM_CON0);
        con1 = PwmRd(a, PNL_PWM_CON1);
        p->PwmLive = FALSE;
        if (PnlPwmResume(&p->Pwm, en, con0, con1))
            p->High = (en & 1u) ? PNL_HIGH(con1) : 0;
        else
            st = STATUS_DEVICE_NOT_READY;
        KeReleaseSpinLock(&p->Lock, irql);
    }
    Rec(a, MT_STEP_PANEL_PWM, st, en, con0, con1, NT_SUCCESS(st) ? p->Pwm.Source | p->Pwm.Period << 16 : 0);
    return (BOOLEAN)NT_SUCCESS(st);
}

/* ---- start and stop ---- */

/* Check the ACPI route before MwDisplayStart takes the firmware framebuffer.
 * Do not open GPIO pins here: GpioClx may change their levels on connect.
 * Their resource-hub IDs are opened only by the existing panel sequence. */
NTSTATUS MwPanelCheckAcpi(MW_ADAPTER *A)
{
    DXGK_DEVICE_INFO info;
    UCHAR pins[PNL_ROLES], role[PNL_ROLES];
    LARGE_INTEGER ids[PNL_ROLES];
    ULONG gpio = 0, count = 0, have = 0;
    NTSTATUS st = A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info);

    if (NT_SUCCESS(st)) {
        PCM_RESOURCE_LIST list = info.TranslatedResourceList;
        if (list == NULL)
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
        for (ULONG l = 0; NT_SUCCESS(st) && l < list->Count; l++) {
            PCM_PARTIAL_RESOURCE_LIST pl = &list->List[l].PartialResourceList;
            for (ULONG i = 0; i < pl->Count; i++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &pl->PartialDescriptors[i];
                if (d->Type == CmResourceTypeConnection &&
                    d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                    d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
                    if (gpio < PNL_ROLES) {
                        ids[gpio].LowPart = d->u.Connection.IdLowPart;
                        ids[gpio].HighPart = (LONG)d->u.Connection.IdHighPart;
                        for (ULONG j = 0; j < gpio; j++)
                            if (ids[j].QuadPart == ids[gpio].QuadPart)
                                st = STATUS_DEVICE_CONFIGURATION_ERROR;
                    }
                    gpio++;
                }
            }
        }
        if (NT_SUCCESS(st) && gpio != PNL_ROLES)
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (NT_SUCCESS(st))
        st = ReadPnlg(A, pins, sizeof(pins), &count);
    if (NT_SUCCESS(st) && count != PNL_ROLES)
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(st))
        st = PnlMatchPins(pins, count, role, &have);
    if (NT_SUCCESS(st) && have != PNL_ALL_ROLES)
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    Rec(A, MT_STEP_PANEL_ACPI, st, have, gpio, count, 0);
    return st;
}

static PVOID MapBlock(ULONG64 Pa)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Pa;
    return MmMapIoSpaceEx(pa, PN_MAP_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
}

/* PASSIVE_LEVEL, from StartDevice after the display. Trace: PanelDepth,
 * PanelLevelFirmware; the record has the rest. */
void MwPanelStart(MW_ADAPTER *A)
{
    MW_PANEL *p = Pn(A);
    DXGK_DEVICE_INFO info;
    LARGE_INTEGER gpio[16];
    UCHAR pins[16], role[16];
    ULONG ngpio = 0, ni2c = 0, nother = 0, npins = 0, want, have = 0;
    BOOLEAN pwm = FALSE, dsi = FALSE, streaming = FALSE;
    NTSTATUS st;

    RtlZeroMemory(p, sizeof(*p));
    KeInitializeSpinLock(&p->Lock);
    KeInitializeTimer(&p->Timer);
    KeInitializeDpc(&p->Dpc, RampDpc, A);
    KeInitializeMutex(&p->Seq, 0);
    p->Cap = 100;
    p->Level = 100;
    p->FwLevel = 100;
    p->Smooth = TRUE;
    p->Tick = PN_RAMP_TICKS;
    p->RecLevel = TRUE;

    /* GPU0's resources: DISP_PWM0 and DSI0 by address, the connections in
     * their order. */
    st = A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info);
    if (NT_SUCCESS(st)) {
        PCM_RESOURCE_LIST list = info.TranslatedResourceList;
        for (ULONG l = 0; list != NULL && l < list->Count; l++) {
            PCM_PARTIAL_RESOURCE_LIST pl = &list->List[l].PartialResourceList;
            for (ULONG i = 0; i < pl->Count; i++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &pl->PartialDescriptors[i];
                if (d->Type == CmResourceTypeMemory) {
                    ULONG64 s = (ULONG64)d->u.Memory.Start.QuadPart;
                    if (s == MT_PWM_PA && d->u.Memory.Length >= PNL_PWM_BYTES)
                        pwm = TRUE;
                    else if (s == MT_DSI_PA && d->u.Memory.Length >= PNL_DSI_BYTES)
                        dsi = TRUE;
                } else if (d->Type == CmResourceTypeConnection) {
                    LARGE_INTEGER id;
                    id.LowPart = d->u.Connection.IdLowPart;
                    id.HighPart = (LONG)d->u.Connection.IdHighPart;
                    if (d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                        d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
                        if (ngpio < ARRAYSIZE(gpio))
                            gpio[ngpio] = id;
                        ngpio++;
                    } else if (d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
                               d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
                        if (ni2c == 0)
                            p->I2cId = id;
                        ni2c++;
                    } else {
                        nother++;
                    }
                }
            }
        }
    }

    /* Which connection is which pin: PNLG, in the same order. */
    if (ngpio != 0) {
        st = ReadPnlg(A, pins, ARRAYSIZE(pins), &npins);
        if (NT_SUCCESS(st) && (npins != ngpio || ngpio > ARRAYSIZE(gpio)))
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
        if (NT_SUCCESS(st))
            st = PnlMatchPins(pins, npins, role, &have);
        if (NT_SUCCESS(st)) {
            for (ULONG i = 0; i < npins; i++)
                p->GpioId[role[i]] = gpio[i];
        } else {
            have = 0;
        }
    } else {
        st = STATUS_SUCCESS;
    }
    p->I2cHave = ni2c != 0;
    Rec(A, MT_STEP_PANEL_OPEN, st, have, ngpio | ni2c << 8 | nother << 16,
        npins > 0 ? (ULONG)pins[0] | (npins > 1 ? (ULONG)pins[1] << 8 : 0) |
                        (npins > 2 ? (ULONG)pins[2] << 16 : 0) | (npins > 3 ? (ULONG)pins[3] << 24 : 0)
                  : 0,
        npins > 4 ? (ULONG)pins[4] | (npins > 5 ? (ULONG)pins[5] << 8 : 0) |
                        (npins > 6 ? (ULONG)pins[6] << 16 : 0) | (npins > 7 ? (ULONG)pins[7] << 24 : 0)
                  : 0);

    /* DISP_PWM0 as the firmware left it. A BEGIN first: if the block did
     * not answer after all, the read is where it would stop. */
    st = pwm ? PwmClocked(A) : STATUS_NOT_FOUND;
    if (NT_SUCCESS(st)) {
        p->PwmVa = MapBlock(MT_PWM_PA);
        st = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (p->PwmVa != NULL) {
        ULONG en, con0, con1;
        Rec(A, MT_STEP_BEGIN | MT_STEP_PANEL_PWM, STATUS_PENDING, 0, 0, 0, 0);
        en = PwmRd(A, PNL_PWM_EN);
        con0 = PwmRd(A, PNL_PWM_CON0);
        con1 = PwmRd(A, PNL_PWM_CON1);
        PnlPwmIdentify(&p->Pwm, en, con0, con1);
        if ((en & 1u) != 0 && PNL_HIGH(con1) != 0 && p->Pwm.Source != PNL_SRC_SET) {
            p->FwLevel = PnlPercentOf(&p->Pwm, PNL_HIGH(con1));
            p->Level = p->FwLevel;
            p->High = PNL_HIGH(con1);
            p->PwmLive = TRUE;
        }
        Rec(A, MT_STEP_PANEL_PWM, STATUS_SUCCESS, en, con0, con1,
            p->Pwm.Source | p->FwLevel << 8 | p->Pwm.Period << 16);
    } else {
        Rec(A, MT_STEP_PANEL_PWM, st, 0, 0, 0, 0);
    }

    /* The PNL_IO functions. */
    p->Pnl.Io.Ctx = A;
    p->Pnl.Io.Backlight = IoBacklight;
    p->Pnl.Io.PwmBack = IoPwmBack;
    p->Pnl.Io.GpioOpen = IoGpioOpen;
    p->Pnl.Io.GpioWr = IoGpioWr;
    p->Pnl.Io.SleepMs = IoSleepMs;
    p->Pnl.Io.NowMs = IoNowMs;
    p->Pnl.Io.Rec = IoRec;
    p->Pnl.Have = have;
    p->Pnl.State = PNL_LIT;

    /* DSI0 as the firmware left it: streaming video, or nothing of the
     * link is touched. */
    if (dsi)
        p->DsiVa = MapBlock(MT_DSI_PA);
    if (p->DsiVa != NULL) {
        p->Pnl.Io.Dsi.Ctx = A;
        p->Pnl.Io.Dsi.Rd = DsiRd;
        p->Pnl.Io.Dsi.Wr = DsiWr;
        Rec(A, MT_STEP_BEGIN | MT_STEP_PANEL_DSI, STATUS_PENDING, 0, 0, 0, 0);
        streaming = PnlDsiFound(&p->Pnl);
        Rec(A, MT_STEP_PANEL_DSI, streaming ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY,
            DsiRd(A, PNL_DSI_MODE_CTRL), DsiRd(A, PNL_DSI_START),
            DsiRd(A, PNL_DSI_PHY_LCCON) | DsiRd(A, PNL_DSI_PHY_LD0CON) << 8, DsiRd(A, PNL_DSI_INTSTA));
    }

    /* Keep the full bridge power cycle opt-in until verified on hardware. */
    want = MwSetting(A, L"PanelOffLevel", PNL_DEPTH_BACKLIGHT);
    if (want > PNL_DEPTH_PANEL)
        want = PNL_DEPTH_PANEL;
    if (want == PNL_DEPTH_PANEL && (have != PNL_ALL_ROLES || !streaming))
        want = PNL_DEPTH_BACKLIGHT;
    if (want == PNL_DEPTH_BACKLIGHT && (have & PNL_BL_ROLES) != PNL_BL_ROLES)
        want = PNL_DEPTH_PWM;
    p->Pnl.Depth = want;
    p->Started = TRUE;
    MwLog(A, L"PanelDepth", want);
    MwLog(A, L"PanelLevelFirmware", p->FwLevel);

    BridgeCheck(A, 0);
}

/* One of SetPowerState's calls, Seq held. DISP_PWM0 is written by Windows'
 * calls and the ramp again once the adapter is in D0 and PwmBack was not
 * left waiting. */
static void Power(MW_ADAPTER *A, BOOLEAN Adapter, BOOLEAN On, ULONG Action)
{
    MW_PANEL *p = Pn(A);
    ULONG ons = p->Pnl.Ons;
    NTSTATUS st;
    KIRQL irql;

    if (Adapter && !On) {
        KeAcquireSpinLock(&p->Lock, &irql);
        p->PwmPaused = TRUE;
        p->Tick = PN_RAMP_TICKS;
        KeCancelTimer(&p->Timer);
        KeReleaseSpinLock(&p->Lock, irql);
    }
    st = PnlPower(&p->Pnl, Adapter, On, Action);
    if (!p->Pnl.AdapterOff && !p->Pnl.AdapterResume) {
        KeAcquireSpinLock(&p->Lock, &irql);
        if (p->PwmPaused) {
            p->PwmPaused = FALSE;
            if (!p->Dark)
                GoLocked(A, TargetHigh(p), p->Smooth);
        }
        KeReleaseSpinLock(&p->Lock, irql);
        PwmCheck(A);
    }
    if (p->Pnl.State == PNL_LIT && p->Pnl.Ons != ons)
        BridgeCheck(A, 1);
    MwLog(A, L"PanelState", p->Pnl.State);
    if (!NT_SUCCESS(st))
        MwLog(A, L"Fail_Panel", (ULONG)st);
}

/* PASSIVE_LEVEL, from the adapter's stop and from RemoveDevice; safe to
 * repeat. The panel lit again for whoever has the screen next (Basic
 * Display, the next start), also when the stop comes out of D0, then
 * everything let go: a pin keeps its level (IoRestrictionNoneAndPreserve). */
void MwPanelStop(MW_ADAPTER *A)
{
    MW_PANEL *p = Pn(A);
    KIRQL irql;

    if (!p->Started)
        return;
    KeWaitForSingleObject(&p->Seq, Executive, KernelMode, FALSE, NULL);
    if (p->Pnl.State != PNL_LIT) {
        p->Pnl.ChildOff = FALSE;
        Power(A, p->Pnl.AdapterOff, TRUE, PNL_ACTION_NONE);
    }
    KeAcquireSpinLock(&p->Lock, &irql);
    p->Tick = PN_RAMP_TICKS;
    p->Started = FALSE;
    KeReleaseSpinLock(&p->Lock, irql);
    KeCancelTimer(&p->Timer);
    KeFlushQueuedDpcs();
    Rec(A, MT_STEP_PANEL_STOP, STATUS_SUCCESS, p->Pnl.State, p->Pnl.Offs, p->Pnl.Ons, p->Pnl.Unwinds);
    MwLog(A, L"PanelSets", p->Sets);
    MwLog(A, L"PanelRamps", p->Ramps);
    MwLog(A, L"PanelLastLevel", p->Level);
    for (ULONG r = 0; r < PNL_ROLES; r++)
        ConnClose(&p->Gpio[r]);
    ConnClose(&p->I2c);
    KeReleaseMutex(&p->Seq, FALSE);
    if (p->PwmVa != NULL)
        MmUnmapIoSpace(p->PwmVa, PN_MAP_BYTES);
    if (p->DsiVa != NULL)
        MmUnmapIoSpace(p->DsiVa, PN_MAP_BYTES);
    p->PwmVa = NULL;
    p->DsiVa = NULL;
}

/* PASSIVE_LEVEL. Serialize both notifications and the optional read of
 * the bridge with removal. Windows takes no failure from SetPowerState. */
static void PanelPower(MW_ADAPTER *A, BOOLEAN Adapter, DEVICE_POWER_STATE State, POWER_ACTION Action)
{
    MW_PANEL *p = Pn(A);

    if (!p->Started)
        return;
    KeWaitForSingleObject(&p->Seq, Executive, KernelMode, FALSE, NULL);
    if (p->Started)
        Power(A, Adapter, State == PowerDeviceD0, (ULONG)Action);
    KeReleaseMutex(&p->Seq, FALSE);
}

void MwPanelPower(MW_ADAPTER *A, DEVICE_POWER_STATE State, POWER_ACTION Action)
{
    PanelPower(A, FALSE, State, Action);
}

void MwPanelAdapterPower(MW_ADAPTER *A, DEVICE_POWER_STATE State, POWER_ACTION Action)
{
    PanelPower(A, TRUE, State, Action);
}

/* DxgkDdiSystemDisplayEnable (display.c), any IRQL: no other processor runs,
 * so no lock. Without a panel started it is as the firmware left it. */
BOOLEAN MwPanelBugcheck(MW_ADAPTER *A)
{
    MW_PANEL *p = Pn(A);
    PNL_REGS r = PwmRegs(A);

    return !p->Started || PnlBugcheck(&p->Pnl, p->Dark, &r, &p->Pwm, TargetHigh(p));
}

#endif /* MALI_SOC_MT6789 */
