// SPDX-License-Identifier: GPL-2.0
/*
 * Zero-copy scan-out on the MediaTek MT6789 (Teclast T70 Pro): OVL reads
 * primaries and back buffers through the display IOMMU (0x14016000), so a
 * flip of a primary in the framebuffer's layout is one register write in
 * the blank, however VidMm placed its pages. docs/MT6789-DISPLAY.md,
 * "Zero-copy scan-out", has the design and the lease it needs.
 *
 * The multimedia IOMMU, its SMI larbs and GCE belong to another driver,
 * which leases a window of IO addresses and the switch of OVL's ports to
 * this one (MTD_IOMMU in mtdisp.h): mtkvcu, through the interface in
 * drivers/common/MtkMmIommuInterface.h. This file never writes an IOMMU or
 * larb register itself. Without the lease (mtkvcu not started before this
 * adapter, or not owning the IOMMU) the ports stay as the firmware left
 * them (bypassed), and 2a and 2b read in place only the primaries that are
 * physically contiguous below 4 GB.
 *
 * Slot states change under the interrupt's lock (MtdSync), as the flip
 * state does. A primary's entries go in and out under MmuLock (memory.c),
 * the back buffers' at the start and stop; the lease is called outside the
 * interrupt's lock, except Ports, which is only register writes.
 */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

#include "mtdisp.h"
#include "MtkMmIommuInterface.h"

C_ASSERT(MTI_ST_NOT_FOUND == STATUS_NOT_FOUND);
C_ASSERT(MTI_ST_CONFIG == STATUS_DEVICE_CONFIGURATION_ERROR);
C_ASSERT(MTI_ST_NOINTERFACE == STATUS_NOINTERFACE);
C_ASSERT(MTI_IF_VERSION == MTK_MM_IOMMU_DISPLAY_VERSION);

#define MTD_IO_HOLD             400000ull       /* 40 ms: two frames at 50 Hz, after a slot leaves the screen */
#define MTD_IO_BUSY_TRIES       10              /* 10 ms each: OVL still on a slot being unmapped */
#define MTD_IO_PORT_TRIES       8               /* blanks waited for to switch the ports */
#define MTD_IO_RECS             8               /* map failures recorded */

/* SCAN_IOMMU's events (V[0]) */
#define MTD_IO_EV_OFF           0       /* ScanIommu 0 */
#define MTD_IO_EV_NO_LEASE      1       /* no lease: Bind stopped at a step (MTI_BIND_*) */
#define MTD_IO_EV_WINDOW        2       /* the window leased cannot hold the slots */
#define MTD_IO_EV_BACK_MAP      3       /* a back buffer's entries failed */
#define MTD_IO_EV_TRANSLATE     4       /* OVL's ports translate */
#define MTD_IO_EV_PORTS         5       /* the ports could not be switched */
#define MTD_IO_EV_FAULT         6       /* the IOMMU reported a fault on OVL's ports */
#define MTD_IO_EV_BYPASS        7       /* OVL's ports bypass the IOMMU again */
#define MTD_IO_EV_MAP           8       /* a primary's entries failed */
#define MTD_IO_EV_RELEASED      9       /* the lease given back */
#define MTD_IO_EV_KEPT          10      /* a slot kept: OVL still read it when its primary let go */
#define MTD_IO_EV_D0            11      /* back in D0, the ports could not be set again */

typedef struct _MTD_IOCTX {
    MW_MTDISP *D;
    mts_u64 Owner;
    ULONG Idx;
    ULONG64 Wait;
    BOOLEAN Translate, Ok;
    NTSTATUS Status;
    ULONG Result;
} MTD_IOCTX;

#define MTD_IO_PORT_DONE        0
#define MTD_IO_PORT_REFUSED     1       /* OVL not on the framebuffer, or a frame waits */
#define MTD_IO_PORT_NOT_BLANK   2
#define MTD_IO_PORT_FAILED      3       /* the lease's Ports failed */

static void Rec(MW_ADAPTER *A, NTSTATUS St, ULONG Ev, ULONG V1, ULONG V2, ULONG V3)
{
    MwMt6789Rec(A, MT_STEP_SCAN_IOMMU, St, Ev, V1, V2, V3);
}

/* ---- the lease's discovery: MtiBind's kernel calls ---- */

typedef struct _MTD_BINDCTX {
    MTD_IOMMU *L;
    PWSTR List;                 /* IoGetDeviceInterfaces' paths, freed by Bind */
    PDEVICE_OBJECT Dev;
    MTK_MM_IOMMU_DISPLAY_INTERFACE If;
} MTD_BINDCTX;

static mts_s32 BFind(void *Ctx, mts_u32 *Paths)
{
    MTD_BINDCTX *b = (MTD_BINDCTX *)Ctx;
    NTSTATUS st;

    *Paths = 0;
    b->List = NULL;
    st = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MM_IOMMU, NULL, 0, &b->List);
    if (NT_SUCCESS(st) && b->List != NULL)
        for (PWSTR p = b->List; *p != L'\0'; p += wcslen(p) + 1)
            (*Paths)++;
    return st;
}

/* The path ends in the reference string, which sends the open to the
 * lease rather than to the codec service; the file object is kept. */
static mts_s32 BOpen(void *Ctx)
{
    MTD_BINDCTX *b = (MTD_BINDCTX *)Ctx;
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, b->List);
    return IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &b->L->File, &b->Dev);
}

/* IRP_MN_QUERY_INTERFACE at the top of mtkvcu's stack, as mt6789_host.c
 * asks SPM0. L gets the calls and the dereference whatever MtiBind then
 * decides, so that its way back can use them. */
static mts_s32 BQuery(void *Ctx, MTI_IFACE *If)
{
    MTD_BINDCTX *b = (MTD_BINDCTX *)Ctx;
    MTK_MM_IOMMU_DISPLAY_INTERFACE *q = &b->If;
    MTD_IOMMU *L = b->L;
    PDEVICE_OBJECT top = IoGetAttachedDeviceReference(b->Dev);
    IO_STATUS_BLOCK iosb;
    PIO_STACK_LOCATION sp;
    KEVENT done;
    PIRP irp;
    NTSTATUS st;

    RtlZeroMemory(q, sizeof(*q));
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp == NULL) {
        ObDereferenceObject(top);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1;
    sp->Parameters.QueryInterface.Size = sizeof(*q);
    sp->Parameters.QueryInterface.Version = MTK_MM_IOMMU_DISPLAY_VERSION;
    sp->Parameters.QueryInterface.Interface = (PINTERFACE)q;
    sp->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    st = IoCallDriver(top, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    ObDereferenceObject(top);
    If->Size = q->Header.Size;
    If->Version = q->Header.Version;
    If->Calls = q->Acquire != NULL && q->Map != NULL && q->Unmap != NULL && q->Invalidate != NULL &&
                q->Ports != NULL && q->Faults != NULL && q->Release != NULL;
    If->Deref = q->Header.InterfaceDereference != NULL;
    L->Context = q->Header.Context;
    L->Dereference = q->Header.InterfaceDereference;
    L->Map = q->Map;
    L->Unmap = q->Unmap;
    L->Invalidate = q->Invalidate;
    L->Ports = q->Ports;
    L->Faults = q->Faults;
    L->Release = q->Release;
    return st;
}

static mts_s32 BAcquire(void *Ctx, mts_u64 FbPa, mts_u32 FbBytes, mts_u64 *Token, mts_u32 *Base, mts_u32 *Size)
{
    MTD_BINDCTX *b = (MTD_BINDCTX *)Ctx;
    ULONGLONG token = 0;
    ULONG base = 0, size = 0;
    NTSTATUS st = b->If.Acquire(b->If.Header.Context, FbPa, FbBytes, &token, &base, &size);

    *Token = token;
    *Base = base;
    *Size = size;
    return st;
}

static void BRelease(void *Ctx, mts_u64 Token)
{
    MTD_IOMMU *L = ((MTD_BINDCTX *)Ctx)->L;
    L->Release(L->Context, Token);
}

static void BDeref(void *Ctx)
{
    MTD_IOMMU *L = ((MTD_BINDCTX *)Ctx)->L;
    L->Dereference(L->Context);
}

static void BClose(void *Ctx)
{
    MTD_IOMMU *L = ((MTD_BINDCTX *)Ctx)->L;
    ObDereferenceObject(L->File);
    L->File = NULL;
}

static void BindIo(MTI_BIND_IO *Io, MTD_BINDCTX *B)
{
    Io->Ctx = B;
    Io->Find = BFind;
    Io->Open = BOpen;
    Io->Query = BQuery;
    Io->Acquire = BAcquire;
    Io->Release = BRelease;
    Io->Deref = BDeref;
    Io->Close = BClose;
}

/* The lease, PASSIVE_LEVEL: mtkvcu's interface found, opened and asked for
 * (MtiBind has the steps and the way back from each), and acquired for the
 * framebuffer FbPa, FbBytes. On success L holds the calls, the token, the
 * window, the interface's reference and the file object; the framebuffer
 * is entered at its own address and invalidated. B says how far it got. */
static NTSTATUS Bind(ULONG64 FbPa, ULONG FbBytes, MTD_IOMMU *L, MTI_BIND *B)
{
    MTD_BINDCTX b;
    MTI_BIND_IO io;
    NTSTATUS st;

    RtlZeroMemory(L, sizeof(*L));
    RtlZeroMemory(&b, sizeof(b));
    b.L = L;
    BindIo(&io, &b);
    st = MtiBind(&io, sizeof(MTK_MM_IOMMU_DISPLAY_INTERFACE), FbPa, FbBytes, B);
    if (b.List != NULL)
        ExFreePool(b.List);
    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(L, sizeof(*L));
        return st;
    }
    L->Token = B->Token;
    L->WindowBase = B->Base;
    L->WindowSize = B->Size;
    return STATUS_SUCCESS;
}

/* ---- under the interrupt's lock ---- */

static BOOLEAN SyncTake(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    MTI_SPACE *S = &c->D->Io;

    /* A primary only while the ports translate; a back buffer before. */
    if (c->Owner > MTD_IO_BACK_OWNERS && S->Port != MTI_PORT_TRANSLATE)
        c->Idx = MTI_NONE;
    else
        c->Idx = MtiTake(S, c->Owner);
    return TRUE;
}

static BOOLEAN SyncMapped(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    MtiMapped(&c->D->Io, c->Idx, c->Ok);
    return TRUE;
}

static BOOLEAN SyncWait(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    c->Wait = MtiUnmapWait(&c->D->Io, c->Idx, &c->D->F, MtdNow(), MTD_IO_HOLD);
    return TRUE;
}

static BOOLEAN SyncLeft(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    MtiLeft(&c->D->Io, c->Idx);
    return TRUE;
}

static BOOLEAN SyncFault(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    MtiFault(&c->D->Io);
    return TRUE;
}

/* The back buffers' addresses in the flip state: their slots' while the
 * ports translate, their own otherwise. Only while none is on the screen
 * or waiting (MtiCanTranslate, MtiCanBypass). */
static void BackAddresses(MW_MTDISP *D, BOOLEAN Translate)
{
    for (ULONG i = 0; i < D->Backs; i++) {
        ULONG s = MtiFind(&D->Io, MTD_IO_BACK_OWNER(i));
        D->F.BackPa[i] = Translate && s != MTI_NONE ? MtiIova(&D->Io, s) : (mts_u64)D->BackPa[i].QuadPart;
    }
}

/* OVL's ports to translation or back, in a blank, while OVL reads the
 * framebuffer (the same picture either way: it is entered at its own
 * address). Out of D0 OVL reads nothing: the owner keeps the setting for
 * the next power-on. */
static BOOLEAN SyncPorts(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    MW_MTDISP *D = c->D;
    mts_u64 ovl = D->Paused ? D->Io.Fb : (mts_u64)MtdR(D->Ovl, OVL_L_ADDR(D->Layer));

    if (c->Translate ? !MtiCanTranslate(&D->Io, ovl, &D->F) : !MtiCanBypass(&D->Io, ovl, &D->F)) {
        c->Result = MTD_IO_PORT_REFUSED;
        return TRUE;
    }
    if (!D->Paused && !MtdInBlank(D)) {
        c->Result = MTD_IO_PORT_NOT_BLANK;
        return TRUE;
    }
    c->Status = D->Lease.Ports(D->Lease.Context, D->Lease.Token, D->OvlIndex, c->Translate);
    if (!NT_SUCCESS(c->Status)) {
        c->Result = MTD_IO_PORT_FAILED;
        return TRUE;
    }
    D->Io.Port = c->Translate ? MTI_PORT_TRANSLATE : MTI_PORT_BYPASS;
    BackAddresses(D, c->Translate);
    c->Result = MTD_IO_PORT_DONE;
    return TRUE;
}

/* ---- the lease's calls, MmuLock or PASSIVE_LEVEL ---- */

static ULONG Pages(MW_MTDISP *D)
{
    return (D->Io.FbBytes + PAGE_SIZE - 1) >> PAGE_SHIFT;
}

/* Slot I's entries for Pfn[0..Pages), invalidated; on failure none is
 * left in. */
static NTSTATUS Enter(MW_MTDISP *D, ULONG I, const PFN_NUMBER *Pfn, ULONG N)
{
    MTD_IOMMU *L = &D->Lease;
    ULONG iova = MtiIova(&D->Io, I);
    NTSTATUS st = L->Map(L->Context, L->Token, iova, Pfn, N);

    if (!NT_SUCCESS(st))
        return st;
    st = L->Invalidate(L->Context, L->Token, iova, N << PAGE_SHIFT);
    if (!NT_SUCCESS(st))
        L->Unmap(L->Context, L->Token, iova, N);
    return st;
}

/* Slot I's entries out and invalidated. */
static void Remove(MW_MTDISP *D, ULONG I)
{
    MTD_IOMMU *L = &D->Lease;
    ULONG iova = MtiIova(&D->Io, I);

    L->Unmap(L->Context, L->Token, iova, Pages(D));
    (void)L->Invalidate(L->Context, L->Token, iova, Pages(D) << PAGE_SHIFT);
}

/* Switch the ports in one of the next blanks: TRUE once done. */
static BOOLEAN SwitchPorts(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN Translate)
{
    MTD_IOCTX c;

    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    c.Translate = Translate;
    for (ULONG i = 0; i < MTD_IO_PORT_TRIES; i++) {
        if (!D->Paused)
            (void)MtdWaitBlank(A, D, 40000);
        (void)MtdSync(A, SyncPorts, &c);
        if (c.Result != MTD_IO_PORT_NOT_BLANK)
            break;
    }
    if (c.Result != MTD_IO_PORT_DONE) {
        Rec(A, c.Result == MTD_IO_PORT_FAILED ? c.Status : STATUS_UNSUCCESSFUL, MTD_IO_EV_PORTS, c.Result, Translate,
            D->Io.Port);
        return FALSE;
    }
    return TRUE;
}

/* Every slot's entries out, the lease given back. OVL reads the
 * framebuffer or nothing; Release puts the ports back to bypass if a
 * switch here failed, before the framebuffer's entry goes. Then the
 * interface's reference and the file object, in the owner's order. */
static void Unbind(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_BINDCTX b;
    MTI_BIND_IO io;

    for (ULONG i = 0; i < D->Io.Count; i++)
        if (D->Io.Slot[i].State != MTI_FREE)
            Remove(D, i);
    RtlZeroMemory(&b, sizeof(b));
    b.L = &D->Lease;
    BindIo(&io, &b);
    MtiBindDrop(&io, TRUE, D->Lease.Token, TRUE);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_RELEASED, D->Io.Taken, D->Io.Left | D->IoUnsafe << 16,
        D->Io.NoSlot | D->IoRefused << 16);
    D->IoBound = FALSE;
    RtlZeroMemory(&D->Lease, sizeof(D->Lease));
    RtlZeroMemory(&D->Io, sizeof(D->Io));
}

/* MwScanStart, 2a or 2b chosen, before the display state is published
 * (PASSIVE_LEVEL): with the lease, the back buffers get their slots and
 * OVL's ports go to translation. Without it, nothing changes. */
void MtdIoStart(MW_ADAPTER *A, MW_MTDISP *D)
{
    PFN_NUMBER *pfn = NULL;
    MTI_BIND bind;
    NTSTATUS st;
    ULONG why, n;

    RtlZeroMemory(&D->Io, sizeof(D->Io));
    D->IoSetting = MwSetting(A, L"ScanIommu", 1);
    if (D->IoSetting == 0) {
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_OFF, 0, 0, 0);
        return;
    }
    st = Bind((ULONG64)A->Fb.PhysicAddress.QuadPart, (ULONG)A->FbSize, &D->Lease, &bind);
    if (!NT_SUCCESS(st)) {
        Rec(A, st, MTD_IO_EV_NO_LEASE, bind.Step, bind.Paths, (bind.If.Version & 0xFFFFu) | bind.If.Size << 16);
        return;
    }
    D->IoBound = TRUE;
    why = MtiInit(&D->Io, D->Lease.WindowBase, D->Lease.WindowSize, (mts_u64)A->Fb.PhysicAddress.QuadPart,
                  (mts_u32)A->FbSize, D->Backs);
    if (why != MTI_WINDOW_OK) {
        Rec(A, STATUS_UNSUCCESSFUL, MTD_IO_EV_WINDOW, why, D->Lease.WindowBase, D->Lease.WindowSize);
        Unbind(A, D);
        return;
    }
    D->Io.FbIn = TRUE;          /* Bind's promise */
    n = Pages(D);
    pfn = (PFN_NUMBER *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)n * sizeof(PFN_NUMBER), MW_TAG);
    if (pfn == NULL) {
        Rec(A, STATUS_INSUFFICIENT_RESOURCES, MTD_IO_EV_BACK_MAP, 0, 0, 0);
        Unbind(A, D);
        return;
    }
    for (ULONG i = 0; i < D->Backs; i++) {
        MTD_IOCTX c;
        RtlZeroMemory(&c, sizeof(c));
        c.D = D;
        c.Owner = MTD_IO_BACK_OWNER(i);
        (void)MtdSync(A, SyncTake, &c);
        st = STATUS_NO_MEMORY;
        if (c.Idx != MTI_NONE) {
            for (ULONG k = 0; k < n; k++)
                pfn[k] = (PFN_NUMBER)(D->BackPa[i].QuadPart >> PAGE_SHIFT) + k;
            st = Enter(D, c.Idx, pfn, n);
        }
        c.Ok = NT_SUCCESS(st);
        (void)MtdSync(A, SyncMapped, &c);
        if (!c.Ok) {
            Rec(A, st, MTD_IO_EV_BACK_MAP, i, c.Idx, 0);
            ExFreePoolWithTag(pfn, MW_TAG);
            Unbind(A, D);
            return;
        }
    }
    ExFreePoolWithTag(pfn, MW_TAG);
    if (!SwitchPorts(A, D, TRUE)) {
        Unbind(A, D);
        return;
    }
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_TRANSLATE, D->Io.Base, D->Io.Size, D->Io.Count | D->Backs << 8);
}

/* MwScanMap with the ports translating (MmuLock held, APC_LEVEL): a
 * primary in the framebuffer's layout gets a slot with its pages, and the
 * slot's address. FALSE: it is copied. */
BOOLEAN MtdIoMap(MW_ADAPTER *A, MW_MTDISP *D, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Count)
{
    MTD_IOCTX c;
    NTSTATUS st;
    ULONG need = Pages(D);

    if (!D->IoBound || Count < need)
        return FALSE;
    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    c.Owner = (mts_u64)(ULONG_PTR)P;
    (void)MtdSync(A, SyncTake, &c);
    if (c.Idx == MTI_NONE)
        return FALSE;
    st = Enter(D, c.Idx, Pfn, need);
    c.Ok = NT_SUCCESS(st);
    (void)MtdSync(A, SyncMapped, &c);
    if (!c.Ok) {
        if (D->IoMapFails++ < MTD_IO_RECS)
            Rec(A, st, MTD_IO_EV_MAP, c.Idx, D->IoMapFails, 0);
        return FALSE;
    }
    P->ScanIova = MtiIova(&D->Io, c.Idx);
    return TRUE;
}

/* MwScanUnmap, OVL moved off the primary already (MmuLock held,
 * APC_LEVEL): slot I's entries come out once OVL cannot be reading it.
 * FALSE: OVL still reads it; the slot is kept with its entries (its pages
 * stay readable to OVL, never written) until the stop, and the caller
 * falls back to copying. */
BOOLEAN MtdIoUnmap(MW_ADAPTER *A, MW_MTDISP *D, ULONG I)
{
    MTD_IOCTX c;
    ULONG busy = 0;

    if (!D->IoBound)
        return TRUE;
    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    c.Idx = I;
    for (;;) {
        LARGE_INTEGER rel;
        (void)MtdSync(A, SyncWait, &c);
        if (c.Wait == 0)
            break;
        if (c.Wait == MTI_BUSY) {
            if (++busy > MTD_IO_BUSY_TRIES) {
                D->IoUnsafe++;
                Rec(A, STATUS_UNSUCCESSFUL, MTD_IO_EV_KEPT, I, D->IoUnsafe, 0);
                return FALSE;
            }
            c.Wait = 100000;
        }
        rel.QuadPart = -(LONGLONG)(c.Wait < MTD_IO_HOLD ? c.Wait : MTD_IO_HOLD);
        KeDelayExecutionThread(KernelMode, FALSE, &rel);
    }
    Remove(D, I);
    (void)MtdSync(A, SyncLeft, &c);
    return TRUE;
}

/* MwScanCheck (DISPATCH_LEVEL): a fault the IOMMU's owner saw on OVL's
 * ports ends translation; the caller falls back to copying. */
ULONG MtdIoCheck(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_IOCTX c;
    ULONG n, last = 0;

    if (!D->IoBound || D->Io.Port != MTI_PORT_TRANSLATE || D->Io.Failed)
        return MTD_WHY_NONE;
    n = D->Lease.Faults(D->Lease.Context, D->Lease.Token, &last);
    if (n == D->IoFaults)
        return MTD_WHY_NONE;
    D->IoFaults = n;
    D->IoFaultAddr = last;
    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    (void)MtdSync(A, SyncFault, &c);
    return MTD_WHY_IOMMU_FAULT;
}

/* The copy thread's fallback, OVL on the framebuffer and copying from now
 * on (PASSIVE_LEVEL): the ports bypass the IOMMU again, as the firmware
 * left them. Slots stay until their primaries let go. */
void MtdIoFallback(MW_ADAPTER *A, MW_MTDISP *D)
{
    if (!D->IoBound || D->Io.Port != MTI_PORT_TRANSLATE)
        return;
    if (D->Io.Failed)
        Rec(A, STATUS_UNSUCCESSFUL, MTD_IO_EV_FAULT, D->IoFaults, D->IoFaultAddr, 0);
    if (SwitchPorts(A, D, FALSE))
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_BYPASS, D->Why, D->Io.Failed, 0);
}

/* MwScanPower, back in D0 with OVL on the framebuffer (PASSIVE_LEVEL):
 * the owner restores the IOMMU and OVL's ports at the power-on; the
 * setting is asked for again all the same, as both read the framebuffer
 * alike. A why to fall back with, or none. */
ULONG MtdIoPower(MW_ADAPTER *A, MW_MTDISP *D)
{
    NTSTATUS st;

    if (!D->IoBound || D->Io.Port != MTI_PORT_TRANSLATE)
        return MTD_WHY_NONE;
    st = D->Lease.Ports(D->Lease.Context, D->Lease.Token, D->OvlIndex, TRUE);
    if (NT_SUCCESS(st))
        return MTD_WHY_NONE;
    Rec(A, st, MTD_IO_EV_D0, D->Io.Port, 0, 0);
    return MTD_WHY_IOMMU_STATE;
}

/* MwScanStop, OVL on the framebuffer and done with any slot (PASSIVE_LEVEL):
 * the ports bypass, every entry out, the lease given back. */
void MtdIoStop(MW_ADAPTER *A, MW_MTDISP *D)
{
    if (!D->IoBound)
        return;
    if (D->Io.Port == MTI_PORT_TRANSLATE && SwitchPorts(A, D, FALSE))
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_BYPASS, D->Why, D->Io.Failed, 1);
    Unbind(A, D);
}

#endif /* MALI_SOC_MT6789 */
