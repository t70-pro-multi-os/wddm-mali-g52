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
 * larb register itself. Without the lease the ports stay as the firmware
 * left them (bypassed), and 2a and 2b read in place only the primaries
 * that are physically contiguous below 4 GB. mtkvcu may start after this
 * adapter, go, and come back: its arrival binds the lease late, at the
 * next flip boundary, and its query-remove or removal has the lease
 * handed back first, the flips copied again (MTI_LIFE in mtiova_calc.h).
 *
 * Slot states change under the interrupt's lock (MtdSync), as the flip
 * state does. A primary's entries go in and out under MmuLock (memory.c),
 * the back buffers' at a bind and a hand-back; the lease is called outside
 * the interrupt's lock, except Ports, which is only register writes.
 * Acquire and Release are called with IoLock alone (PASSIVE_LEVEL).
 */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

#include "mtdisp.h"
#include "MtkMmIommuInterface.h"
#include <initguid.h>
#include <wdmguid.h>

C_ASSERT(MTI_ST_NOT_FOUND == STATUS_NOT_FOUND);
C_ASSERT(MTI_ST_CONFIG == STATUS_DEVICE_CONFIGURATION_ERROR);
C_ASSERT(MTI_ST_NOINTERFACE == STATUS_NOINTERFACE);
C_ASSERT(MTI_IF_VERSION == MTK_MM_IOMMU_DISPLAY_VERSION);

#define MTD_IO_HOLD             400000ull       /* 40 ms: two frames at 50 Hz, after a slot leaves the screen */
#define MTD_IO_BUSY_TRIES       10              /* 10 ms each: OVL still on a slot being unmapped */
#define MTD_IO_PORT_TRIES       8               /* blanks waited for to switch the ports */
#define MTD_IO_LATCH_TRIES      8               /* 10 ms each: the frame waiting shown before OVL goes to the framebuffer */
#define MTD_IO_RECS             8               /* map failures recorded */
#define MTD_IO_REPLAY           MTI_MAX_SLOTS   /* mapped primaries looked at when the ports change */

/* SCAN_IOMMU's events (V[0]) */
#define MTD_IO_EV_OFF           0       /* ScanIommu 0 */
#define MTD_IO_EV_NO_LEASE      1       /* no lease: Bind stopped at a step (MTI_BIND_*) */
#define MTD_IO_EV_WINDOW        2       /* the window leased cannot hold the slots */
#define MTD_IO_EV_BACK_MAP      3       /* a back buffer's entries failed */
#define MTD_IO_EV_TRANSLATE     4       /* OVL's ports translate */
#define MTD_IO_EV_PORTS         5       /* the ports could not be switched */
#define MTD_IO_EV_FAULT         6       /* the IOMMU reported a fault on OVL's ports */
#define MTD_IO_EV_BYPASS        7       /* OVL's ports bypass the IOMMU again (MTD_IO_AT_*) */
#define MTD_IO_EV_MAP           8       /* a primary's entries failed */
#define MTD_IO_EV_RELEASED      9       /* the lease given back */
#define MTD_IO_EV_KEPT          10      /* a slot kept: OVL still read it when its primary let go */
#define MTD_IO_EV_D0            11      /* back in D0, the ports could not be set again */
#define MTD_IO_EV_ARRIVED       12      /* the owner's interface arrived */
#define MTD_IO_EV_LATE          13      /* bound after the start: OVL's ports translate */
#define MTD_IO_EV_GOING         14      /* the owner's query-remove, removal, or its cancel (MTD_IO_GO_*) */
#define MTD_IO_EV_DEFERRED      15      /* arrived out of D0: the bind waits for D0 */
#define MTD_IO_EV_WATCH         16      /* a notification could not be registered */

/* SCAN_IOMMU 7's V[3]: what put the ports back to bypass */
#define MTD_IO_AT_FALLBACK      0
#define MTD_IO_AT_STOP          1
#define MTD_IO_AT_OWNER         2       /* the owner going */
#define MTD_IO_AT_UNDO          3       /* a late bind that failed part way */

/* SCAN_IOMMU 14's V[1] */
#define MTD_IO_GO_QUERY         1       /* GUID_TARGET_DEVICE_QUERY_REMOVE */
#define MTD_IO_GO_REMOVED       2       /* GUID_TARGET_DEVICE_REMOVE_COMPLETE */
#define MTD_IO_GO_CANCELLED     3       /* GUID_TARGET_DEVICE_REMOVE_CANCELLED */

typedef struct _MTD_IOCTX {
    MW_MTDISP *D;
    mts_u64 Owner;
    ULONG Idx;
    ULONG64 Wait;
    BOOLEAN Translate, Ok;
    NTSTATUS Status;
    ULONG Result;
    const MTI_SPACE *Space;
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

/* A lease given back, in the owner's order (PASSIVE_LEVEL): Release, then
 * InterfaceDereference, then the file object. */
static void Drop(MTD_IOMMU *L)
{
    MTD_BINDCTX b;
    MTI_BIND_IO io;

    RtlZeroMemory(&b, sizeof(b));
    b.L = L;
    BindIo(&io, &b);
    MtiBindDrop(&io, TRUE, L->Token, TRUE);
    RtlZeroMemory(L, sizeof(*L));
}

/* Whether an owner's interface is there now (PASSIVE_LEVEL). */
static BOOLEAN OwnerThere(void)
{
    PWSTR list = NULL;
    BOOLEAN there = FALSE;

    if (NT_SUCCESS(IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_MM_IOMMU, NULL, 0, &list)) && list != NULL) {
        there = list[0] != L'\0';
        ExFreePool(list);
    }
    return there;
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

/* The gate shut (Ok) or open; Result: a frame still waits for its blank. */
static BOOLEAN SyncMoving(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    c->D->Io.Moving = c->Ok;
    c->Result = c->D->F.Pending.Buf != MTS_BUF_NONE;
    return TRUE;
}

/* A lease bound late: its space in place of the empty one. */
static BOOLEAN SyncPublish(PVOID Context)
{
    MTD_IOCTX *c = (MTD_IOCTX *)Context;
    c->D->Io = *c->Space;
    return TRUE;
}

/* A lease handed back: no space, the back buffers at their own addresses,
 * the gate still shut. */
static BOOLEAN SyncEmpty(PVOID Context)
{
    MW_MTDISP *D = ((MTD_IOCTX *)Context)->D;
    RtlZeroMemory(&D->Io, sizeof(D->Io));
    D->Io.Moving = 1;
    BackAddresses(D, FALSE);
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

/* Each back buffer's slot with its pages, before the ports translate.
 * FALSE: one failed (recorded); what went in comes out with the rest. */
static BOOLEAN BackSlots(MW_ADAPTER *A, MW_MTDISP *D)
{
    ULONG n = Pages(D);
    PFN_NUMBER *pfn = (PFN_NUMBER *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)n * sizeof(PFN_NUMBER), MW_TAG);
    NTSTATUS st;

    if (pfn == NULL) {
        Rec(A, STATUS_INSUFFICIENT_RESOURCES, MTD_IO_EV_BACK_MAP, 0, 0, 0);
        return FALSE;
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
            return FALSE;
        }
    }
    ExFreePoolWithTag(pfn, MW_TAG);
    return TRUE;
}

/* The primaries VidMm has mapped and that hold no slot, mapped again for
 * the ports as they are now (MmuLock held: none of them is unmapped or
 * freed meanwhile, as both take MmuLock first): slots while translating,
 * their physical pages while bypassed. Returns how many read in place. */
static ULONG Replay(MW_ADAPTER *A, MW_MTDISP *D)
{
    MW_ALLOCATION *p[MTD_IO_REPLAY];
    ULONG n = 0, inPlace = 0;
    KIRQL irql;

    if (!A->GpuUp)
        return 0;
    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs && n < MTD_IO_REPLAY; e = e->Flink) {
        MW_ALLOCATION *q = CONTAINING_RECORD(e, MW_ALLOCATION, Live);
        if ((q->Flags & MW_ALLOC_PRIMARY) && q->Mapped && q->Mdl != NULL && q->MdlPages != 0 &&
            MtiFind(&D->Io, (mts_u64)(ULONG_PTR)q) == MTI_NONE)
            p[n++] = q;
    }
    KeReleaseSpinLock(&A->LiveLock, irql);
    for (ULONG i = 0; i < n; i++) {
        MwScanMap(A, p[i], MmGetMdlPfnArray(p[i]->Mdl) + p[i]->MdlPage, p[i]->MdlPages);
        if (p[i]->ScanIova != 0)
            inPlace++;
    }
    return inPlace;
}

/* The gate, CopyLock held (the copy thread waits): shut, no primary is
 * read in place, and the frame already waiting is let through its blank,
 * so that what OVL then shows from the framebuffer is the newest picture;
 * open, the flips go on. */
static void Gate(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN Shut)
{
    MTD_IOCTX c;

    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    c.Ok = Shut;
    (void)MtdSync(A, SyncMoving, &c);
    for (ULONG i = 0; Shut && c.Result && !D->Paused && D->Mode != MTD_MODE_COPY && i < MTD_IO_LATCH_TRIES; i++) {
        LARGE_INTEGER wait;
        wait.QuadPart = -100000;        /* 10 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
        (void)MtdSync(A, SyncMoving, &c);
    }
}

/* At the start, before the display state is published: every slot's
 * entries out, the lease given back. OVL reads the framebuffer; Release
 * puts the ports back to bypass if a switch here failed, before the
 * framebuffer's entry goes. */
static void Unbind(MW_ADAPTER *A, MW_MTDISP *D)
{
    for (ULONG i = 0; i < D->Io.Count; i++)
        if (D->Io.Slot[i].State != MTI_FREE)
            Remove(D, i);
    Drop(&D->Lease);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_RELEASED, D->Io.Taken, D->Io.Left | D->IoUnsafe << 16,
        D->Io.NoSlot | D->IoRefused << 16);
    D->IoBound = FALSE;
    RtlZeroMemory(&D->Io, sizeof(D->Io));
}

/* The lease handed back while the display state is published (IoLock
 * held, PASSIVE_LEVEL). The flips wait (CopyLock, the gate); the newest
 * one shown, its picture goes into the framebuffer and OVL there; the
 * ports to bypass in a blank; then every entry out, the primaries that
 * had slots mapped again by their physical pages (or copied), the space
 * emptied, and the lease given back in the owner's order. The picture on
 * the screen stays the same throughout. At: MTD_IO_AT_*. */
static void Release(MW_ADAPTER *A, MW_MTDISP *D, ULONG At)
{
    MTD_IOCTX c;
    MTD_IOMMU lease;
    ULONG taken, left, noslot;
    BOOLEAN bypassed;

    if (!D->IoBound)
        return;
    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    ExAcquireFastMutex(&A->CopyLock);
    Gate(A, D, TRUE);
    if (D->Mode != MTD_MODE_COPY && !D->Paused && !D->Bugcheck)
        MtdToFb(A, D);
    bypassed = D->Io.Port != MTI_PORT_TRANSLATE;
    if (!bypassed && SwitchPorts(A, D, FALSE)) {
        bypassed = TRUE;
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_BYPASS, D->Why, D->Io.Failed, At);
    }
    if (!bypassed && !D->Paused) {
        /* Not switched in a blank: Release bypasses the ports. OVL reads
         * the framebuffer, but may have read a slot until its last frame. */
        LARGE_INTEGER hold;
        hold.QuadPart = -(LONGLONG)MTD_IO_HOLD;
        KeDelayExecutionThread(KernelMode, FALSE, &hold);
    }
    ExAcquireFastMutex(&A->MmuLock);
    for (ULONG i = 0; i < D->Io.Count; i++) {
        MTI_SLOT *s = &D->Io.Slot[i];
        if (s->State == MTI_READY && s->Owner > MTD_IO_BACK_OWNERS)
            ((MW_ALLOCATION *)(ULONG_PTR)s->Owner)->ScanIova = 0;
        if (s->State != MTI_FREE)
            Remove(D, i);
    }
    taken = D->Io.Taken;
    left = D->Io.Left | D->IoUnsafe << 16;
    noslot = D->Io.NoSlot | D->IoRefused << 16;
    D->IoBound = FALSE;
    /* No Faults call is under way past its IoBound check. */
    ExWaitForRundownProtectionRelease(&D->IoUse);
    lease = D->Lease;
    RtlZeroMemory(&D->Lease, sizeof(D->Lease));
    ExReInitializeRundownProtection(&D->IoUse);
    (void)MtdSync(A, SyncEmpty, &c);
    (void)Replay(A, D);
    ExReleaseFastMutex(&A->MmuLock);
    Gate(A, D, FALSE);
    ExReleaseFastMutex(&A->CopyLock);
    Drop(&lease);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_RELEASED, taken, left, noslot);
}

/* The owner's query-remove and removal, on its device (IoLock held). */
static DRIVER_NOTIFICATION_CALLBACK_ROUTINE TargetCb;

static void Target(MW_ADAPTER *A, MW_MTDISP *D)
{
    PVOID entry = NULL;
    NTSTATUS st;

    if (D->IoTarget != NULL || D->Lease.File == NULL || MwDriverObject == NULL)
        return;
    st = IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0, D->Lease.File, MwDriverObject, TargetCb,
                                        D, &entry);
    if (!NT_SUCCESS(st)) {
        Rec(A, st, MTD_IO_EV_WATCH, 1, 0, 0);
        return;
    }
    D->IoTarget = entry;
}

/* The worker's bind (IoLock held, PASSIVE_LEVEL, D0, a scan mode on): the
 * lease, its window and the back buffers' slots while the flips go on;
 * then at the next flip boundary, the flips waiting, OVL on the
 * framebuffer with the newest picture, the ports to translation in a
 * blank, the primaries VidMm has mapped given slots, and the flips go on
 * through the IOMMU. FALSE: nothing is held. */
static BOOLEAN LateBind(MW_ADAPTER *A, MW_MTDISP *D)
{
    ULONG64 fb = (ULONG64)A->Fb.PhysicAddress.QuadPart;
    MTD_IOMMU lease;
    MTI_BIND bind;
    MTI_SPACE s;
    MTD_IOCTX c;
    NTSTATUS st;
    ULONG why, inPlace;

    st = Bind(fb, (ULONG)A->FbSize, &lease, &bind);
    if (!NT_SUCCESS(st)) {
        Rec(A, st, MTD_IO_EV_NO_LEASE, bind.Step, bind.Paths, (bind.If.Version & 0xFFFFu) | bind.If.Size << 16);
        return FALSE;
    }
    why = MtiInit(&s, lease.WindowBase, lease.WindowSize, fb, (mts_u32)A->FbSize, D->Backs);
    if (why != MTI_WINDOW_OK) {
        Rec(A, STATUS_UNSUCCESSFUL, MTD_IO_EV_WINDOW, why, lease.WindowBase, lease.WindowSize);
        Drop(&lease);
        return FALSE;
    }
    s.FbIn = 1;                 /* Bind's promise */
    s.Moving = 1;
    RtlZeroMemory(&c, sizeof(c));
    c.D = D;
    c.Space = &s;
    ExAcquireFastMutex(&A->CopyLock);
    if (D->Mode == MTD_MODE_COPY || D->WantFallback != 0) {
        /* Copying from now on: nothing to bind for. */
        ExReleaseFastMutex(&A->CopyLock);
        Drop(&lease);
        return FALSE;
    }
    ExAcquireFastMutex(&A->MmuLock);
    (void)MtdSync(A, SyncPublish, &c);
    D->Lease = lease;
    KeMemoryBarrier();
    D->IoBound = TRUE;
    ExReleaseFastMutex(&A->MmuLock);
    if (!BackSlots(A, D))
        goto back;
    Gate(A, D, TRUE);
    MtdToFb(A, D);
    if (!SwitchPorts(A, D, TRUE))
        goto back;
    ExAcquireFastMutex(&A->MmuLock);
    inPlace = Replay(A, D);
    ExReleaseFastMutex(&A->MmuLock);
    Gate(A, D, FALSE);
    ExReleaseFastMutex(&A->CopyLock);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_LATE, D->Io.Base, D->Io.Size, D->Io.Count | D->Backs << 8 | inPlace << 16);
    Target(A, D);
    return TRUE;
back:
    ExReleaseFastMutex(&A->CopyLock);
    Release(A, D, MTD_IO_AT_UNDO);
    return FALSE;
}

/* ---- the owner's arrival and going ---- */

static BOOLEAN Scanning(const MW_MTDISP *D)
{
    return D->IoSetting != 0 && D->Mode != MTD_MODE_COPY && D->WantFallback == 0 && !D->Bugcheck;
}

static IO_WORKITEM_ROUTINE_EX LateWork;

/* IoLifeLock held: the worker queued unless it runs already (it looks at
 * the life again before it ends). FALSE once the stop has begun. */
static BOOLEAN Queue(MW_MTDISP *D)
{
    if (D->IoQueued)
        return TRUE;
    if (D->IoWork == NULL || !ExAcquireRundownProtection(&D->IoCalls))
        return FALSE;
    D->IoQueued = TRUE;
    IoQueueWorkItemEx(D->IoWork, LateWork, DelayedWorkQueue, D);
    return TRUE;
}

/* The worker (PASSIVE_LEVEL): a bind for each arrival that asked for one,
 * one at a time with the power changes and the hand-backs. */
_Use_decl_annotations_
static VOID LateWork(PVOID IoObject, PVOID Context, PIO_WORKITEM Item)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;
    MW_ADAPTER *A = D->IoA;
    BOOLEAN again;

    UNREFERENCED_PARAMETER(IoObject);
    UNREFERENCED_PARAMETER(Item);
    do {
        KIRQL irql;
        BOOLEAN go;
        ULONG deferred;

        (void)KeWaitForSingleObject(&D->IoLock, Executive, KernelMode, FALSE, NULL);
        KeAcquireSpinLock(&D->IoLifeLock, &irql);
        deferred = D->IoLife.Deferred;
        go = (BOOLEAN)MtiLifeWork(&D->IoLife, D->Paused, Scanning(D), D->IoBound, D->IoTarget != NULL);
        deferred = D->IoLife.Deferred != deferred ? D->IoLife.Deferred : 0;
        KeReleaseSpinLock(&D->IoLifeLock, irql);
        if (deferred != 0)
            Rec(A, STATUS_SUCCESS, MTD_IO_EV_DEFERRED, deferred, 0, 0);
        if (go) {
            BOOLEAN ok = LateBind(A, D);
            KeAcquireSpinLock(&D->IoLifeLock, &irql);
            MtiLifeBound(&D->IoLife, ok);
            KeReleaseSpinLock(&D->IoLifeLock, irql);
        }
        KeReleaseMutex(&D->IoLock, FALSE);
        KeAcquireSpinLock(&D->IoLifeLock, &irql);
        again = D->IoLife.State == MTI_LIFE_QUEUED;
        if (!again)
            D->IoQueued = FALSE;
        KeReleaseSpinLock(&D->IoLifeLock, irql);
    } while (again);
    ExReleaseRundownProtection(&D->IoCalls);
}

/* The owner's interface arrived, or its removal was cancelled. */
static void Arrive(MW_ADAPTER *A, MW_MTDISP *D)
{
    KIRQL irql;
    ULONG was, n;
    BOOLEAN q = FALSE;

    KeAcquireSpinLock(&D->IoLifeLock, &irql);
    was = D->IoLife.State;
    if (MtiLifeArrived(&D->IoLife))
        q = Queue(D);
    n = D->IoLife.Arrivals;
    KeReleaseSpinLock(&D->IoLifeLock, irql);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_ARRIVED, was, n, q);
}

/* The owner going (PASSIVE_LEVEL): the lease handed back before this
 * returns, so that nothing of the display holds the owner's device. */
static void Going(MW_ADAPTER *A, MW_MTDISP *D, ULONG What)
{
    KIRQL irql;
    ULONG was;

    (void)KeWaitForSingleObject(&D->IoLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&D->IoLifeLock, &irql);
    was = D->IoLife.State;
    (void)MtiLifeGoing(&D->IoLife);
    KeReleaseSpinLock(&D->IoLifeLock, irql);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_GOING, What, was, D->IoBound);
    Release(A, D, MTD_IO_AT_OWNER);
    KeReleaseMutex(&D->IoLock, FALSE);
}

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE ArrivalCb;

_Use_decl_annotations_
static NTSTATUS ArrivalCb(PVOID Notification, PVOID Context)
{
    const PLUGPLAY_NOTIFICATION_HEADER *n = (const PLUGPLAY_NOTIFICATION_HEADER *)Notification;
    MW_MTDISP *D = (MW_MTDISP *)Context;

    if (!ExAcquireRundownProtection(&D->IoCalls))
        return STATUS_SUCCESS;
    if (IsEqualGUID(&n->Event, &GUID_DEVICE_INTERFACE_ARRIVAL))
        Arrive(D->IoA, D);
    ExReleaseRundownProtection(&D->IoCalls);
    return STATUS_SUCCESS;
}

/* On the owner's device, as the PnP manager asks: the file object and the
 * interface's reference let go at the query-remove, the registration
 * kept until the removal is complete or cancelled. A cancel binds again;
 * after a removal, an owner already there again does. */
_Use_decl_annotations_
static NTSTATUS TargetCb(PVOID Notification, PVOID Context)
{
    const PLUGPLAY_NOTIFICATION_HEADER *n = (const PLUGPLAY_NOTIFICATION_HEADER *)Notification;
    MW_MTDISP *D = (MW_MTDISP *)Context;
    MW_ADAPTER *A = D->IoA;
    ULONG what = 0;

    if (!ExAcquireRundownProtection(&D->IoCalls))
        return STATUS_SUCCESS;
    if (IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_QUERY_REMOVE))
        what = MTD_IO_GO_QUERY;
    else if (IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_REMOVE_COMPLETE))
        what = MTD_IO_GO_REMOVED;
    else if (IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_REMOVE_CANCELLED))
        what = MTD_IO_GO_CANCELLED;
    if (what == MTD_IO_GO_QUERY || what == MTD_IO_GO_REMOVED)
        Going(A, D, what);
    if (what == MTD_IO_GO_REMOVED || what == MTD_IO_GO_CANCELLED) {
        PVOID t = InterlockedExchangePointer(&D->IoTarget, NULL);
        if (t != NULL)
            (void)IoUnregisterPlugPlayNotificationEx(t);
    }
    if (what == MTD_IO_GO_CANCELLED)
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_GOING, what, D->IoLife.State, 0);
    if (what == MTD_IO_GO_CANCELLED || (what == MTD_IO_GO_REMOVED && OwnerThere()))
        Arrive(A, D);
    ExReleaseRundownProtection(&D->IoCalls);
    return STATUS_SUCCESS;
}

/* ---- the display's side ---- */

/* MwScanStart, D just allocated (zeroed): what the lease's life needs,
 * before anything can use it. */
void MtdIoInit(MW_ADAPTER *A, MW_MTDISP *D)
{
    D->IoA = A;
    KeInitializeMutex(&D->IoLock, 0);
    KeInitializeSpinLock(&D->IoLifeLock);
    ExInitializeRundownProtection(&D->IoCalls);
    ExInitializeRundownProtection(&D->IoUse);
    MtiLifeStart(&D->IoLife, 0, 0);
    if (MwDriverObject != NULL) {
        D->IoWork = (PIO_WORKITEM)ExAllocatePool2(POOL_FLAG_NON_PAGED, IoSizeofWorkItem(), MW_TAG);
        if (D->IoWork != NULL)
            IoInitializeWorkItem(MwDriverObject, D->IoWork);
    }
}

/* MwScanStart, 2a or 2b chosen, before the display state is published
 * (PASSIVE_LEVEL): with the owner there, the lease, the back buffers'
 * slots and OVL's ports to translation. Without it, nothing changes until
 * the owner arrives (MtdIoWatch). */
void MtdIoStart(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTI_BIND bind;
    NTSTATUS st;
    ULONG why;

    RtlZeroMemory(&D->Io, sizeof(D->Io));
    D->IoSetting = MwSetting(A, L"ScanIommu", 1);
    if (D->IoSetting == 0) {
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_OFF, 0, 0, 0);
        return;
    }
    MtiLifeStart(&D->IoLife, 1, 0);
    st = Bind((ULONG64)A->Fb.PhysicAddress.QuadPart, (ULONG)A->FbSize, &D->Lease, &bind);
    D->IoStartPaths = bind.Paths;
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
    if (!BackSlots(A, D) || !SwitchPorts(A, D, TRUE)) {
        Unbind(A, D);
        return;
    }
    MtiLifeStart(&D->IoLife, 1, 1);
    Rec(A, STATUS_SUCCESS, MTD_IO_EV_TRANSLATE, D->Io.Base, D->Io.Size, D->Io.Count | D->Backs << 8);
}

/* MwScanStart, the display state published (PASSIVE_LEVEL): the owner's
 * arrivals watched from here on, and its going while the start's lease is
 * held. An owner that arrived between the start's look and now is bound
 * as one arriving later is. */
void MtdIoWatch(MW_ADAPTER *A, MW_MTDISP *D)
{
    NTSTATUS st;

    if (D->IoLife.State == MTI_LIFE_OFF || MwDriverObject == NULL)
        return;
    (void)KeWaitForSingleObject(&D->IoLock, Executive, KernelMode, FALSE, NULL);
    if (D->IoBound)
        Target(A, D);
    KeReleaseMutex(&D->IoLock, FALSE);
    st = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, 0,
                                        (PVOID)&GUID_DEVINTERFACE_MTK_MM_IOMMU, MwDriverObject, ArrivalCb, D,
                                        &D->IoArrival);
    if (!NT_SUCCESS(st)) {
        D->IoArrival = NULL;
        Rec(A, st, MTD_IO_EV_WATCH, 0, 0, 0);
        return;
    }
    if (!D->IoBound && D->IoStartPaths == 0 && OwnerThere())
        Arrive(A, D);
}

/* MwScanPower: a power change runs alone against a bind and a hand-back. */
void MtdIoHold(MW_MTDISP *D)
{
    (void)KeWaitForSingleObject(&D->IoLock, Executive, KernelMode, FALSE, NULL);
}

/* The power change done: in D0 a bind that waited for it is queued. */
void MtdIoLet(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN D0)
{
    KIRQL irql;

    UNREFERENCED_PARAMETER(A);
    KeAcquireSpinLock(&D->IoLifeLock, &irql);
    if (MtiLifePower(&D->IoLife, D0))
        (void)Queue(D);
    KeReleaseSpinLock(&D->IoLifeLock, irql);
    KeReleaseMutex(&D->IoLock, FALSE);
}

/* MwScanStop, first (PASSIVE_LEVEL): no arrival, going or late bind from
 * here on, and none still running. */
void MtdIoQuiet(MW_ADAPTER *A, MW_MTDISP *D)
{
    KIRQL irql;
    PVOID t;

    UNREFERENCED_PARAMETER(A);
    KeAcquireSpinLock(&D->IoLifeLock, &irql);
    MtiLifeStop(&D->IoLife);
    KeReleaseSpinLock(&D->IoLifeLock, irql);
    if (D->IoArrival != NULL) {
        (void)IoUnregisterPlugPlayNotificationEx(D->IoArrival);
        D->IoArrival = NULL;
    }
    ExWaitForRundownProtectionRelease(&D->IoCalls);
    /* After the worker: a bind it finished registers for the owner's
     * removal. A callback still delivered does nothing now. */
    t = InterlockedExchangePointer(&D->IoTarget, NULL);
    if (t != NULL)
        (void)IoUnregisterPlugPlayNotificationEx(t);
    if (D->IoWork != NULL) {
        IoUninitializeWorkItem(D->IoWork);
        ExFreePoolWithTag(D->IoWork, MW_TAG);
        D->IoWork = NULL;
    }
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
 * stay readable to OVL, never written) until the lease is handed back,
 * and the caller falls back to copying. */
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
 * ports ends translation; the caller falls back to copying. IoUse keeps a
 * hand-back from giving the lease back during the call. */
ULONG MtdIoCheck(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_IOCTX c;
    ULONG n, last = 0;

    if (!ExAcquireRundownProtection(&D->IoUse))
        return MTD_WHY_NONE;
    if (!D->IoBound || D->Io.Port != MTI_PORT_TRANSLATE || D->Io.Failed) {
        ExReleaseRundownProtection(&D->IoUse);
        return MTD_WHY_NONE;
    }
    n = D->Lease.Faults(D->Lease.Context, D->Lease.Token, &last);
    ExReleaseRundownProtection(&D->IoUse);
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
        Rec(A, STATUS_SUCCESS, MTD_IO_EV_BYPASS, D->Why, D->Io.Failed, MTD_IO_AT_FALLBACK);
}

/* MwScanPower, back in D0 with OVL on the framebuffer (PASSIVE_LEVEL,
 * IoLock held): the owner restores the IOMMU and OVL's ports at the
 * power-on; the setting is asked for again all the same, as both read the
 * framebuffer alike. A why to fall back with, or none. */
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

/* MwScanStop, after MtdIoQuiet, OVL on the framebuffer (PASSIVE_LEVEL):
 * the ports bypass, every entry out, the lease given back. */
void MtdIoStop(MW_ADAPTER *A, MW_MTDISP *D)
{
    (void)KeWaitForSingleObject(&D->IoLock, Executive, KernelMode, FALSE, NULL);
    Release(A, D, MTD_IO_AT_STOP);
    KeReleaseMutex(&D->IoLock, FALSE);
}

#endif /* MALI_SOC_MT6789 */
