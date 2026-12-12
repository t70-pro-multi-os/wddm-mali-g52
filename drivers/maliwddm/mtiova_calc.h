/* SPDX-License-Identifier: GPL-2.0 */
/*
 * maliwddm on the MT6789: the IO addresses through which OVL reads
 * primaries and back buffers via the display IOMMU, so that a flip needs
 * no copy (docs/MT6789-DISPLAY.md, "Zero-copy scan-out"). No kernel calls,
 * so tests/mtdisplay-host runs it as the driver does.
 *
 * The IOMMU belongs to its owner's driver, which leases a window of IO
 * addresses to this one. The window is cut into slots of the framebuffer's
 * size: one per back buffer for as long as the lease is held, and one per
 * primary while VidMm has it mapped. The GOP framebuffer is entered at its
 * own physical address, outside the window, so the picture OVL shows stays
 * the same when its ports change between physical addresses and
 * translation.
 *
 * The rules this file keeps:
 *  - OVL is given an address only once its entries are in and the range
 *    has been invalidated (MTI_READY), and only by the slot's own owner.
 *  - A slot's entries are removed only when OVL neither shows it nor has
 *    it waiting, and Hold has passed since it last left the screen (OVL
 *    may still be reading a frame that began before the write); the slot
 *    is handed out again only after the removal and its invalidation.
 *  - The ports go to translation only while OVL reads the framebuffer,
 *    whose entry is in, with nothing waiting; and back only while OVL
 *    reads the framebuffer with nothing from the window waiting.
 *  - A fault ends it: no slot is handed out again, and with the ports
 *    still translating only the framebuffer may be read.
 *  - While the ports change after the start (Moving: a lease bound late,
 *    or handed back while scanning) no primary is read in place; its
 *    flip waits for the copy thread, which waits for the change.
 */
#ifndef MTIOVA_CALC_H
#define MTIOVA_CALC_H

#include "mtscan_calc.h"

#define MTI_MAX_SLOTS           16u
#define MTI_NONE                0xFFFFFFFFu
#define MTI_ALIGN               0x10000u        /* 64 KiB: room for large pages later */
#define MTI_LIMIT               0x100000000ull  /* OVL issues 32-bit addresses */
#define MTI_BUSY                0xFFFFFFFFFFFFFFFFull

/* a slot */
#define MTI_FREE                0u
#define MTI_MAPPING             1u      /* entries going in; not yet to be read */
#define MTI_READY               2u      /* in and invalidated: OVL may read it */
#define MTI_LEAVING             3u      /* its owner let go; entries still in until it is safe */

/* OVL's ports */
#define MTI_PORT_BYPASS         0u      /* addresses are physical */
#define MTI_PORT_TRANSLATE      1u      /* through the IOMMU */

/* why a window is refused */
#define MTI_WINDOW_OK           0u
#define MTI_WINDOW_SMALL        1u      /* fewer slots than the back buffers and two primaries */
#define MTI_WINDOW_RANGE        2u      /* past 4 GiB, or the framebuffer is */
#define MTI_WINDOW_FB           3u      /* overlaps the framebuffer's entry */
#define MTI_WINDOW_ALIGN        4u      /* not on 64 KiB */

typedef struct _MTI_SLOT {
    mts_u32 State;
    mts_u64 Owner;              /* the primary or back buffer, 0 when free */
    mts_u64 OffAt;              /* when it last left the screen, 0: not shown since it was mapped */
} MTI_SLOT;

typedef struct _MTI_SPACE {
    mts_u32 Base, Size;         /* the leased window */
    mts_u32 SlotBytes;          /* the framebuffer's size, on 64 KiB */
    mts_u32 Count;              /* slots in the window */
    mts_u64 Fb;                 /* the framebuffer: physical address and IO address */
    mts_u32 FbBytes;
    int FbIn;                   /* its entry is in and invalidated */
    mts_u32 Port;               /* MTI_PORT_* */
    int Failed;                 /* a fault was reported */
    int Moving;                 /* the ports are being changed while scanning: no primary in place */
    MTI_SLOT Slot[MTI_MAX_SLOTS];
    mts_u32 Taken, Left, NoSlot;
} MTI_SPACE;

MTS_INLINE mts_u32 MtiRound(mts_u64 Bytes)
{
    return (mts_u32)((Bytes + MTI_ALIGN - 1) & ~(mts_u64)(MTI_ALIGN - 1));
}

/* The window [Base, Base + Size) for a framebuffer of FbBytes at Fb, with
 * Backs back buffers to keep in it. */
MTS_INLINE mts_u32 MtiInit(MTI_SPACE *S, mts_u32 Base, mts_u32 Size, mts_u64 Fb, mts_u32 FbBytes, mts_u32 Backs)
{
    mts_u64 end = (mts_u64)Base + Size;
    mts_u32 slot = MtiRound(FbBytes);

    for (mts_u32 i = 0; i < sizeof(*S); i++)
        ((unsigned char *)S)[i] = 0;
    S->Fb = Fb;
    S->FbBytes = FbBytes;
    S->Port = MTI_PORT_BYPASS;
    if ((Base & (MTI_ALIGN - 1)) != 0)
        return MTI_WINDOW_ALIGN;
    if (FbBytes == 0 || end > MTI_LIMIT || Fb + FbBytes > MTI_LIMIT)
        return MTI_WINDOW_RANGE;
    if (Base < Fb + FbBytes && Fb < end)
        return MTI_WINDOW_FB;
    if (slot == 0 || Size / slot < Backs + 2u)
        return MTI_WINDOW_SMALL;
    S->Base = Base;
    S->Size = Size;
    S->SlotBytes = slot;
    S->Count = Size / slot < MTI_MAX_SLOTS ? Size / slot : MTI_MAX_SLOTS;
    return MTI_WINDOW_OK;
}

MTS_INLINE mts_u32 MtiIova(const MTI_SPACE *S, mts_u32 I)
{
    return S->Base + I * S->SlotBytes;
}

/* The slot Owner holds, in any state but free. */
MTS_INLINE mts_u32 MtiFind(const MTI_SPACE *S, mts_u64 Owner)
{
    for (mts_u32 i = 0; Owner != 0 && i < S->Count; i++)
        if (S->Slot[i].State != MTI_FREE && S->Slot[i].Owner == Owner)
            return i;
    return MTI_NONE;
}

/* The slot whose IO address is Addr. */
MTS_INLINE mts_u32 MtiAt(const MTI_SPACE *S, mts_u64 Addr)
{
    if (S->Count == 0 || Addr < S->Base || Addr >= (mts_u64)S->Base + (mts_u64)S->Count * S->SlotBytes ||
        (Addr - S->Base) % S->SlotBytes != 0)
        return MTI_NONE;
    return (mts_u32)((Addr - S->Base) / S->SlotBytes);
}

/* Inside the window: an IO address, never physical memory OVL may read
 * with its ports bypassed. */
MTS_INLINE int MtiInWindow(const MTI_SPACE *S, mts_u64 Addr)
{
    return S->Count != 0 && Addr >= S->Base && Addr < (mts_u64)S->Base + S->Size;
}

/* A slot for Owner, whose entries go in next: a primary VidMm has just
 * mapped, with the ports translating, or a back buffer before they do.
 * MTI_NONE after a fault, without a window, when it has one already, or
 * when all are taken (a primary is copied then). */
MTS_INLINE mts_u32 MtiTake(MTI_SPACE *S, mts_u64 Owner)
{
    if (S->Failed || Owner == 0 || MtiFind(S, Owner) != MTI_NONE)
        return MTI_NONE;
    for (mts_u32 i = 0; i < S->Count; i++)
        if (S->Slot[i].State == MTI_FREE) {
            S->Slot[i].State = MTI_MAPPING;
            S->Slot[i].Owner = Owner;
            S->Slot[i].OffAt = 0;
            S->Taken++;
            return i;
        }
    S->NoSlot++;
    return MTI_NONE;
}

/* The entries are in and the range invalidated (Ok), or the mapping failed
 * and whatever went in is out again: nothing of it may be read. */
MTS_INLINE void MtiMapped(MTI_SPACE *S, mts_u32 I, int Ok)
{
    if (I >= S->Count || S->Slot[I].State != MTI_MAPPING)
        return;
    if (Ok) {
        S->Slot[I].State = MTI_READY;
    } else {
        S->Slot[I].State = MTI_FREE;
        S->Slot[I].Owner = 0;
    }
}

/* Whether OVL may be pointed at Addr for Owner's picture now (Owner 0: the
 * framebuffer, or a back buffer's own address). */
MTS_INLINE int MtiReadable(const MTI_SPACE *S, mts_u64 Owner, mts_u64 Addr)
{
    mts_u32 i;

    if (S->Moving && Addr != S->Fb)
        return 0;
    if (S->Port == MTI_PORT_BYPASS)
        return Addr != 0 && !MtiInWindow(S, Addr);      /* physical: never the window */
    if (Addr == S->Fb)
        return S->FbIn;
    if (S->Failed)
        return 0;
    i = MtiAt(S, Addr);
    return i != MTI_NONE && S->Slot[i].State == MTI_READY && S->Slot[i].Owner == Owner;
}

/* The address OVL reads changed from Old to New at Now (a write to the
 * layer, under the lock that writes it). */
MTS_INLINE void MtiShownMoved(MTI_SPACE *S, mts_u64 Old, mts_u64 New, mts_u64 Now)
{
    mts_u32 i;

    if (Old == New)
        return;
    i = MtiAt(S, Old);
    if (i != MTI_NONE && S->Slot[i].State != MTI_FREE)
        S->Slot[i].OffAt = Now ? Now : 1;
}

/* The owner of slot I lets go: no new frame may use it. */
MTS_INLINE void MtiLeave(MTI_SPACE *S, mts_u32 I)
{
    if (I < S->Count && (S->Slot[I].State == MTI_READY || S->Slot[I].State == MTI_MAPPING))
        S->Slot[I].State = MTI_LEAVING;
}

/* How long before slot I's entries may come out (F under the same lock
 * the latch takes; Now and Hold in the same unit): 0 now, MTI_BUSY while
 * OVL shows it or has it waiting (the caller moves OVL first). */
MTS_INLINE mts_u64 MtiUnmapWait(const MTI_SPACE *S, mts_u32 I, const MTS_FLIPS *F, mts_u64 Now, mts_u64 Hold)
{
    mts_u64 iova, off;

    if (I >= S->Count)
        return MTI_BUSY;
    iova = MtiIova(S, I);
    if (F->Shown.Pa == iova)
        return MTI_BUSY;
    if (F->Pending.Buf != MTS_BUF_NONE && F->Pending.Pa == iova)
        return MTI_BUSY;
    off = S->Slot[I].OffAt;
    if (off == 0 || Now >= off + Hold)
        return 0;
    return off + Hold - Now;
}

/* The entries are out and the range invalidated: the slot is free. */
MTS_INLINE void MtiLeft(MTI_SPACE *S, mts_u32 I)
{
    if (I >= S->Count || S->Slot[I].State != MTI_LEAVING)
        return;
    S->Slot[I].State = MTI_FREE;
    S->Slot[I].Owner = 0;
    S->Slot[I].OffAt = 0;
    S->Left++;
}

/* The ports may go to translation: no fault, OVL reads the framebuffer
 * (OvlAddr), whose entry is in, and nothing is waiting. */
MTS_INLINE int MtiCanTranslate(const MTI_SPACE *S, mts_u64 OvlAddr, const MTS_FLIPS *F)
{
    return S->Port == MTI_PORT_BYPASS && !S->Failed && S->Count != 0 && S->FbIn && OvlAddr == S->Fb &&
           F->Shown.Pa == S->Fb && F->Pending.Buf == MTS_BUF_NONE;
}

/* The ports may go back to physical addresses: OVL reads the framebuffer,
 * and nothing from the window is waiting. */
MTS_INLINE int MtiCanBypass(const MTI_SPACE *S, mts_u64 OvlAddr, const MTS_FLIPS *F)
{
    return S->Port == MTI_PORT_TRANSLATE && OvlAddr == S->Fb && F->Shown.Pa == S->Fb &&
           !(F->Pending.Buf != MTS_BUF_NONE && MtiInWindow(S, F->Pending.Pa));
}

/* A fault on OVL's ports: no slot is handed out from now on, nothing but
 * the framebuffer is readable. The caller puts OVL on the framebuffer. */
MTS_INLINE void MtiFault(MTI_SPACE *S)
{
    S->Failed = 1;
}

/* Slots in use (mapping, ready or leaving). */
MTS_INLINE mts_u32 MtiUsed(const MTI_SPACE *S)
{
    mts_u32 n = 0;
    for (mts_u32 i = 0; i < S->Count; i++)
        if (S->Slot[i].State != MTI_FREE)
            n++;
    return n;
}

/* ---- the lease's discovery (iommu_mt6789.c Bind) ----
 * The owner's device interface, opened by its reference string, then
 * IRP_MN_QUERY_INTERFACE, then Acquire (drivers/common/MtkMmIommuInterface.h).
 * The kernel calls are behind MTI_BIND_IO. What a failed step leaves taken
 * is given back before MtiBind returns, in the owner's order: Release,
 * then InterfaceDereference, then the file object. */

/* NTSTATUS values MtiBind returns itself */
#define MTI_ST_NOT_FOUND        ((mts_s32)0xC0000225u)  /* STATUS_NOT_FOUND: no owner has published it */
#define MTI_ST_CONFIG           ((mts_s32)0xC0000182u)  /* STATUS_DEVICE_CONFIGURATION_ERROR: more than one */
#define MTI_ST_NOINTERFACE      ((mts_s32)0xC00002B9u)  /* STATUS_NOINTERFACE: not the interface asked for */

#define MTI_IF_VERSION          1u      /* MTK_MM_IOMMU_DISPLAY_VERSION */

/* the step a bind reached (SCAN_IOMMU 1's V[1]) */
#define MTI_BIND_FIND           1u      /* the owner's device interface */
#define MTI_BIND_OPEN           2u      /* its open, by the reference string */
#define MTI_BIND_QUERY          3u      /* IRP_MN_QUERY_INTERFACE */
#define MTI_BIND_SHAPE          4u      /* the interface's size, version and calls */
#define MTI_BIND_ACQUIRE        5u
#define MTI_BIND_DONE           6u

typedef struct _MTI_IFACE {
    mts_u32 Size, Version;      /* the header the query returned */
    int Calls;                  /* Acquire to Release all there */
    int Deref;                  /* InterfaceDereference there */
} MTI_IFACE;

typedef struct _MTI_BIND_IO {
    void *Ctx;
    mts_s32 (*Find)(void *Ctx, mts_u32 *Paths);         /* the interface's paths */
    mts_s32 (*Open)(void *Ctx);                         /* the first path */
    mts_s32 (*Query)(void *Ctx, MTI_IFACE *If);
    mts_s32 (*Acquire)(void *Ctx, mts_u64 FbPa, mts_u32 FbBytes, mts_u64 *Token, mts_u32 *Base, mts_u32 *Size);
    void (*Release)(void *Ctx, mts_u64 Token);
    void (*Deref)(void *Ctx);                           /* InterfaceDereference */
    void (*Close)(void *Ctx);                           /* the file object */
} MTI_BIND_IO;

typedef struct _MTI_BIND {
    mts_u32 Step;               /* MTI_BIND_DONE, or the step that failed */
    mts_u32 Paths;              /* the owner's interfaces found */
    MTI_IFACE If;
    mts_u64 Token;
    mts_u32 Base, Size;         /* the window */
} MTI_BIND;

/* A lease bound, or a bind's way back: Release if it was acquired, then
 * InterfaceDereference if there is one, then the file object. */
MTS_INLINE void MtiBindDrop(const MTI_BIND_IO *Io, int Acquired, mts_u64 Token, int Deref)
{
    if (Acquired)
        Io->Release(Io->Ctx, Token);
    if (Deref)
        Io->Deref(Io->Ctx);
    Io->Close(Io->Ctx);
}

/* PASSIVE_LEVEL. IfSize: the interface the driver was built with. One
 * owner only. On success the lease is held: the caller ends it with
 * MtiBindDrop(Io, 1, B->Token, 1). On failure nothing is held. */
MTS_INLINE mts_s32 MtiBind(const MTI_BIND_IO *Io, mts_u32 IfSize, mts_u64 FbPa, mts_u32 FbBytes, MTI_BIND *B)
{
    mts_s32 st;

    B->Step = MTI_BIND_FIND;
    B->Paths = 0;
    B->If.Size = B->If.Version = 0;
    B->If.Calls = B->If.Deref = 0;
    B->Token = 0;
    B->Base = B->Size = 0;
    st = Io->Find(Io->Ctx, &B->Paths);
    if (st >= 0 && B->Paths != 1)
        st = B->Paths == 0 ? MTI_ST_NOT_FOUND : MTI_ST_CONFIG;
    if (st < 0)
        return st;
    B->Step = MTI_BIND_OPEN;
    st = Io->Open(Io->Ctx);
    if (st < 0)
        return st;
    B->Step = MTI_BIND_QUERY;
    st = Io->Query(Io->Ctx, &B->If);
    if (st < 0) {
        Io->Close(Io->Ctx);
        return st;
    }
    B->Step = MTI_BIND_SHAPE;
    if (B->If.Size < IfSize || B->If.Version != MTI_IF_VERSION || !B->If.Calls || !B->If.Deref) {
        MtiBindDrop(Io, 0, 0, B->If.Deref);
        return MTI_ST_NOINTERFACE;
    }
    B->Step = MTI_BIND_ACQUIRE;
    st = Io->Acquire(Io->Ctx, FbPa, FbBytes, &B->Token, &B->Base, &B->Size);
    if (st < 0) {
        MtiBindDrop(Io, 0, 0, 1);
        return st;
    }
    B->Step = MTI_BIND_DONE;
    return st;
}

/* ---- the lease's life (iommu_mt6789.c) ----
 * The owner's driver and this one start in either order (each waits on
 * SPM0 only), and the owner may go and come back. The adapter's start
 * binds if the owner is there; otherwise the owner's arrival does, on a
 * worker, in D0 and while a scan mode is on, and the flips go through
 * the IOMMU from the next one. The owner going (its query-remove, its
 * removal) has the lease handed back first: the flips copied again, the
 * ports bypassed, every entry out, then Release; a removal cancelled
 * counts as an arrival. What each event leads to is decided here, under
 * one spin lock; the binding and the handing back are done under the
 * lease's mutex, which the power changes take as well. */

#define MTI_LIFE_OFF            0u      /* nothing to bind for: ScanIommu 0, no scan mode, copying, stopped */
#define MTI_LIFE_WAITING        1u      /* no lease: the owner's arrival binds */
#define MTI_LIFE_QUEUED         2u      /* a bind is queued for the worker, or runs on it */
#define MTI_LIFE_DEFERRED       3u      /* arrived out of D0: the bind waits for D0 */
#define MTI_LIFE_BOUND          4u      /* the lease is held */

typedef struct _MTI_LIFE {
    mts_u32 State;
    mts_u32 Arrivals;           /* the owner's interface arrived, or its removal was cancelled */
    mts_u32 Binds;              /* bound by the worker */
    mts_u32 Failed;             /* the worker's binds that failed */
    mts_u32 Deferred;           /* binds that waited for D0 */
    mts_u32 Releases;           /* handed back for the owner */
} MTI_LIFE;

/* The adapter's start: On with ScanIommu set and a scan mode chosen;
 * Bound when the start's own bind holds the lease. */
MTS_INLINE void MtiLifeStart(MTI_LIFE *L, int On, int Bound)
{
    L->Arrivals = L->Binds = L->Failed = L->Deferred = L->Releases = 0;
    L->State = !On ? MTI_LIFE_OFF : Bound ? MTI_LIFE_BOUND : MTI_LIFE_WAITING;
}

/* The owner's interface arrived, or its removal was cancelled: 1 to
 * queue the worker. Nothing while bound, queued or deferred already, or
 * with nothing to bind for. */
MTS_INLINE int MtiLifeArrived(MTI_LIFE *L)
{
    L->Arrivals++;
    if (L->State != MTI_LIFE_WAITING)
        return 0;
    L->State = MTI_LIFE_QUEUED;
    return 1;
}

/* The worker, under the lease's mutex: 1 to bind now. Bound: the lease
 * is held already (the start's bind got there first). Scanning: a scan
 * mode is still on and the IOMMU wanted. Removing: the last owner's
 * removal is still under way (its cancel or the next arrival binds).
 * Paused: out of D0, so the bind waits for D0. */
MTS_INLINE int MtiLifeWork(MTI_LIFE *L, int Paused, int Scanning, int Bound, int Removing)
{
    if (L->State != MTI_LIFE_QUEUED)
        return 0;
    if (Bound) {
        L->State = MTI_LIFE_BOUND;
        return 0;
    }
    if (!Scanning) {
        L->State = MTI_LIFE_OFF;
        return 0;
    }
    if (Removing) {
        L->State = MTI_LIFE_WAITING;
        return 0;
    }
    if (Paused) {
        L->State = MTI_LIFE_DEFERRED;
        L->Deferred++;
        return 0;
    }
    return 1;
}

/* The worker's bind done: Ok when the lease is held and the ports
 * translate; otherwise nothing is held and the next arrival tries again. */
MTS_INLINE void MtiLifeBound(MTI_LIFE *L, int Ok)
{
    if (L->State != MTI_LIFE_QUEUED)
        return;
    if (Ok) {
        L->State = MTI_LIFE_BOUND;
        L->Binds++;
    } else {
        L->State = MTI_LIFE_WAITING;
        L->Failed++;
    }
}

/* D0 again (On) or leaving it: 1 to queue the worker for a bind that
 * waited for D0. */
MTS_INLINE int MtiLifePower(MTI_LIFE *L, int On)
{
    if (!On || L->State != MTI_LIFE_DEFERRED)
        return 0;
    L->State = MTI_LIFE_QUEUED;
    return 1;
}

/* The owner going (its query-remove, or its removal): 1 to hand the
 * lease back now. A bind queued or deferred is dropped with it. */
MTS_INLINE int MtiLifeGoing(MTI_LIFE *L)
{
    if (L->State == MTI_LIFE_BOUND) {
        L->State = MTI_LIFE_WAITING;
        L->Releases++;
        return 1;
    }
    if (L->State == MTI_LIFE_QUEUED || L->State == MTI_LIFE_DEFERRED)
        L->State = MTI_LIFE_WAITING;
    return 0;
}

/* The adapter's stop: nothing is bound from here on; the stop hands back
 * what is held. */
MTS_INLINE void MtiLifeStop(MTI_LIFE *L)
{
    L->State = MTI_LIFE_OFF;
}

#endif
