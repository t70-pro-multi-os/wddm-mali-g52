// SPDX-License-Identifier: GPL-2.0
/*
 * Scan-out on the MediaTek MT6789 (Teclast T70 Pro): the scanout.c API.
 * docs/MT6789-DISPLAY.md has the whole, with its sources.
 *
 * The firmware (LK, then Mu-Silicium's GOP) leaves DSI0 in video mode, fed
 * by OVL0_2L -> OVL0 -> RDMA0 (direct link) -> the colour blocks -> DSI0,
 * with one OVL layer reading the GOP framebuffer that dxgkrnl hands over.
 * There are three modes:
 *
 * - 0, copy. Every flip is copied by the CPU into that framebuffer
 *   (command.c), and no display register is written. It is the fallback
 *   whenever a check here fails.
 * - 2a, blank. The driver owns two or three back buffers of its own:
 *   contiguous, below 4 GB, in the framebuffer's layout. The copy thread
 *   copies each flip into a back buffer that OVL neither reads nor is
 *   about to read, turning it for a rotated path. The layer's address is
 *   switched to that buffer in the vertical blank. The emulated vsync's
 *   timer is aimed at the blank, from the phase learned from OVL's line
 *   counter (mtscan_calc.h). A primary in the framebuffer's layout is read
 *   in place instead: through the display IOMMU when its owner leases it
 *   (iommu_mt6789.c), otherwise only if it is itself contiguous and below
 *   4 GB.
 * - 2b, frame done. As 2a, but the address is switched, and the vsync
 *   reported, from DSI0's FRAME_DONE interrupt (GSIV 333) when GPU0 has
 *   that interrupt.
 *
 * Every MT6789 display block bypasses its shadow registers (the stock DRM's
 * need_bypass_shadow), so a register takes effect as soon as it is written.
 * The stock driver keeps OVL from tearing only by writing after DSI0's end
 * of frame (its GCE waits for disp_dsi0_eof). This file does the same with
 * the CPU: OVL's address is written only while OVL waits for the next start
 * of frame, with time left before that start.
 *
 * Locking: the flip state (D->F) belongs to the interrupt's lock. It is
 * changed in the ISR, in SetVidPnSourceAddress (which dxgkrnl calls at
 * DIRQL for an MMIO flip), and elsewhere through DxgkCbSynchronizeExecution
 * (MwSynchronize). The phase (D->Ph) belongs to the vsync tick.
 */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

#include "wddm2.h"
#include "vsync_calc.h"
#include "mtdisp.h"

C_ASSERT(sizeof(PFN_NUMBER) == sizeof(mts_u64));
C_ASSERT(MTS_ALLOC_PRIMARY == MW_ALLOC_PRIMARY && MTS_ALLOC_SCANOUT == MW_ALLOC_SCANOUT &&
         MTS_ALLOC_CPU == MW_ALLOC_CPU);

#define MTD_GSIV_DSI0           333u
#define MTD_PA_LIMIT            0x100000000ull  /* OVL's addresses are 32 bits on the MT6789 */
#define MTD_AIM_ROWS            12              /* a tick: this many rows into the blank */
#define MTD_SAMPLE_EVERY        8               /* one frame in this many gets a tick inside the picture */
#define MTD_LEARN_TICKS         90              /* ticks stepped through the frame before the mode's period again */
#define MTD_SPIN_US             400             /* the longest a tick waits for the blank */
#define MTD_LEAD                6000            /* 600 us: the closest a tick is set ahead */
#define MTD_DEFER_LIMIT         120             /* ticks in a row a flip may wait: 2 s at 60 Hz */
#define MTD_PROBE_TICKS         30              /* ticks for FRAME_DONE to show it arrives */
#define MTD_PROBE_DONES         3
#define MTD_SILENT_TICKS        30              /* ticks without FRAME_DONE before 2b is given up */
#define MTD_UNDERFLOW_CHECKS    8

#define MW_SCAN_TICK_LEGACY     0
#define MW_SCAN_TICK_VSYNC      1
#define MW_SCAN_TICK_QUIET      2

/* Where each block is, and its clock in MMSYS CG_CON0 (0: not checked). */
static const struct {
    ULONG64 Pa;
    ULONG Cg;
} Blocks[MTD_BLOCKS] = {
    { 0x14005000ull, 1u << 2 },         /* MTD_OVL, OVL0 */
    { 0x14006000ull, 1u << 4 },         /* MTD_OVL2L, OVL0_2L */
    { 0x14007000ull, 1u << 3 },         /* MTD_RDMA, RDMA0 */
    { 0x14013000ull, 1u << 19 },        /* MTD_DSI, DSI0 */
    { 0x14000000ull, 0 },               /* MTD_MMSYS, config */
    { 0x14009000ull, MMSYS_CG_COLOR0 },
    { 0x1400B000ull, MMSYS_CG_CCORR0 },
    { 0x1400C000ull, MMSYS_CG_AAL0 },
    { 0x1400D000ull, MMSYS_CG_GAMMA0 },
    { 0x1400E000ull, MMSYS_CG_POSTMASK0 },
    { 0x1400F000ull, MMSYS_CG_DITHER0 },
};
#define MTD_BLOCK_SIZE          0x1000u

typedef struct _MTD_CTX {
    MW_ADAPTER *A;
    MW_MTDISP *D;
    MW_ALLOCATION *P;
    LONG Seq;
    ULONG64 Addr, Tick, T, Owner;
    ULONG Idx, Buf, Flow, Row, Why;
    ULONG Format, Shape, Pitch;     /* a refused flip's allocation, read under the lock */
    int Result;
    BOOLEAN Shown, AnyTime;         /* AnyTime: SyncLatch outside a blank too */
} MTD_CTX;

#define MTD_SNAP_NOTHING        0       /* the newest flip is already taken */
#define MTD_SNAP_DONE           1       /* done as it stands, or queued to be read in place */
#define MTD_SNAP_COPY           2       /* to be copied into back buffer Idx */
#define MTD_SNAP_NO_BACK        3       /* no back buffer free: after the next blank */
#define MTD_SNAP_REFUSED        4       /* an allocation the scan-out does not show: done as it stands */

/* SCAN_FLIP (0xB0) V0: the event. */
#define MTD_FLIP_EV_CAPS        0       /* direct and independent flip offered, or not */
#define MTD_FLIP_EV_REFUSED     1       /* a flip to an allocation the scan-out does not show */
#define MTD_FLIP_EV_SUMS        2       /* the refusals and the underruns since the start */
#define MTD_FLIP_REC_FIRST      8       /* refusals recorded one by one, then every 64th */

static ULONG64 Now(void)
{
    ULONG64 qpc;
    return KeQueryInterruptTimePrecise(&qpc);
}

ULONG64 MtdNow(void)
{
    return Now();
}

static PUCHAR OvlAny(MW_MTDISP *D)
{
    return D->Ovl != NULL ? D->Ovl : D->Blk[MTD_OVL];
}

static BOOLEAN FsmWaiting(ULONG Flow)
{
    ULONG fsm = OVL_FSM(Flow);
    return fsm == OVL_FSM_WAIT_SOF || fsm == OVL_FSM_IDLE;
}

/* OVL has the whole frame read and its next start of frame is far enough
 * off: with the phase locked and sampled in the last two seconds, the
 * blank's end LeadRows before the next row 0; otherwise OVL's state alone.
 * OVL idle (the panel stopped) reads nothing at all. */
static BOOLEAN BlankAt(MW_MTDISP *D, ULONG Flow, ULONG64 T)
{
    if (OVL_FSM(Flow) == OVL_FSM_IDLE)
        return TRUE;
    if (OVL_FSM(Flow) != OVL_FSM_WAIT_SOF)
        return FALSE;
    if (D->Ph.Locked && (mts_s64)T - D->Ph.Anchor < 20000000) {
        MTS_WINDOW w = MtsBlank(&D->Ph, MtsFrameZero(&D->Ph, (mts_s64)T), 0, D->LeadRows);
        return (mts_s64)T <= w.Close;
    }
    return TRUE;
}

/* Under the interrupt's lock: OVL is in the blank now. */
BOOLEAN MtdInBlank(MW_MTDISP *D)
{
    PUCHAR ovl = OvlAny(D);
    return ovl != NULL && BlankAt(D, MtdR(ovl, OVL_FLOW_CTRL_DBG), Now());
}

/* Polls for the blank, up to MaxUs. Any IRQL up to DISPATCH_LEVEL; below
 * it, with the phase locked, the thread sleeps until a millisecond before
 * the blank opens instead of spinning through the picture. */
BOOLEAN MtdWaitBlank(MW_ADAPTER *A, MW_MTDISP *D, ULONG MaxUs)
{
    PUCHAR ovl = OvlAny(D);
    UNREFERENCED_PARAMETER(A);

    if (ovl == NULL || D->Paused)
        return FALSE;
    if (D->Ph.Locked && MaxUs >= 20000 && KeGetCurrentIrql() < DISPATCH_LEVEL &&
        !BlankAt(D, MtdR(ovl, OVL_FLOW_CTRL_DBG), Now())) {
        ULONG64 now = Now();
        mts_s64 open = MtsAim(&D->Ph, (mts_s64)now, D->Active, 0);
        if (open - (mts_s64)now > 20000) {
            LARGE_INTEGER rel;
            rel.QuadPart = -(open - (mts_s64)now - 10000);
            KeDelayExecutionThread(KernelMode, FALSE, &rel);
        }
    }
    for (ULONG us = 0;; us += 10) {
        if (BlankAt(D, MtdR(ovl, OVL_FLOW_CTRL_DBG), Now()))
            return TRUE;
        if (us >= MaxUs)
            return FALSE;
        KeStallExecutionProcessor(10);
    }
}

/* The flip whose pixels OVL now reads: what the next vsync reports. */
static void ReportShown(MW_ADAPTER *A, const MTS_FRAME *F)
{
    A->ShownAddr.QuadPart = (LONGLONG)F->FlipAddr;
    A->ShownFlipTick = F->Tick;
    InterlockedExchange(&A->ShownSeq, F->Seq);
    A->ScanShowing = F->Buf != MTS_BUF_FB;
}

/* 2a, and no tick is aimed at the blank for the frame that waits: the vsync
 * is off, or its phase still to be learned (MwScanAim). */
static BOOLEAN Untimed(const MW_ADAPTER *A, const MW_MTDISP *D)
{
    return (!A->VsyncOn || !D->Ph.Locked) && D->Mode == MTD_MODE_BLANK && D->F.Pending.Buf != MTS_BUF_NONE;
}

/* Whether there is something the copy thread can do now. A flip is shown
 * whether or not dxgkrnl wants its vsync (DxgkDdiControlInterrupt says only
 * what is reported, "Saving Energy with VSync Control" that it is off on an
 * idle desktop): with the vsync off the thread also does what the tick
 * would, mode 0's copy (command.c VsyncDpc) and 2a's switch in the blank
 * (Untimed). A flip that finds no back buffer free waits for the blank that
 * frees one. */
static BOOLEAN Work(const MW_ADAPTER *A, const MW_MTDISP *D)
{
    if (D != NULL && (D->Paused || D->Bugcheck))
        return FALSE;
    if (D == NULL || D->Mode == MTD_MODE_COPY)
        return !A->VsyncOn && A->FlipSeq != A->ShownSeq && A->ScanAlloc != NULL && A->SourceVisible;
    return D->WantFallback != 0 || Untimed(A, D) ||
           (A->FlipSeq != D->TakenSeq && MtsFreeBack(&D->F) != MTS_NO_BACK);
}

static void Wake(MW_ADAPTER *A, const MW_MTDISP *D)
{
    if (A->CopyThread != NULL && !A->Stopping && Work(A, D) && InterlockedCompareExchange(&A->CopyBusy, 1, 0) == 0)
        KeSetEvent(&A->CopyEvent, IO_NO_INCREMENT, FALSE);
}

static void WantFallback(MW_ADAPTER *A, MW_MTDISP *D, ULONG Why)
{
    if (InterlockedCompareExchange(&D->WantFallback, (LONG)Why, 0) == 0)
        Wake(A, D);
}

/* A primary for the CPU to copy: its kernel view (MwAllocKva) is cached and
 * the GPU writes past the CPU's caches (GPU0's _CCA is 0), so what they
 * hold of it goes first, or blocks of an older frame are copied. */
static PUCHAR ReadView(MW_ALLOCATION *P)
{
    PUCHAR va = MwAllocKva(P, P->Mdl);

    if (va != NULL)
        MwDcCleanInvalidate(va, (SIZE_T)MtsStaleBytes(P->Flags, P->Size, P->MdlPages));
    return va;
}

/* ---- the framebuffer again ---- */

static BOOLEAN SyncNewestBuf(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    const MTS_FRAME *f = MtsNewest(&c->D->F);

    c->Buf = f->Buf;
    c->Owner = f->Owner;
    c->Seq = f->Seq;
    return TRUE;
}

/* OVL to the framebuffer. A flip that waited is done as it stands, and
 * taken again if it came after the one the framebuffer was given. With
 * c->P (a primary losing its pages), only if OVL still reads that one, and
 * a flip waiting stays: SyncForget dropped that primary's, so it is
 * another primary's (DWM's own, as an application's swap chain shown by
 * direct flip goes) or a back buffer's, newer than the picture the
 * framebuffer is given, and the next blank shows it. */
static BOOLEAN SyncToFb(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;

    if (c->P != NULL && !(D->F.Shown.Buf == MTS_BUF_DIRECT && D->F.Shown.Owner == (mts_u64)(ULONG_PTR)c->P))
        return TRUE;
    if (c->P == NULL && D->F.Pending.Buf != MTS_BUF_NONE) {
        ReportShown(c->A, &D->F.Pending);
        if (D->F.Pending.Seq != c->Seq)
            D->TakenSeq = c->Seq;
    }
    if (D->F.Shown.Buf != MTS_BUF_FB && D->Ovl != NULL && !D->Paused)
        MtdW(D->Ovl, OVL_L_ADDR(D->Layer), (ULONG)D->F.FbPa);
    MtiShownMoved(&D->Io, D->F.Shown.Pa, D->F.FbPa, Now());
    if (c->P != NULL)
        MtsShownGone(&D->F);
    else
        MtsToFb(&D->F);
    c->A->ScanShowing = FALSE;
    c->A->ScanToFbs++;
    return TRUE;
}

/* OVL back to the framebuffer, with the newest frame copied there first
 * (Copy), in a blank if one comes within two frames. IRQL up to
 * DISPATCH_LEVEL; MmuLock not held. A primary read in place is copied
 * under MmuLock, which MwScanUnmap holds before its pages can go: below
 * DISPATCH_LEVEL only (at it, the framebuffer keeps what it had). */
static void ToFb(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN Copy)
{
    MTD_CTX c;
    BOOLEAN locked = Copy && KeGetCurrentIrql() <= APC_LEVEL;

    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    if (locked)
        ExAcquireFastMutex(&A->MmuLock);
    (void)MwSynchronize(A, SyncNewestBuf, &c);
    if (c.Buf != MTS_BUF_FB) {
        if (Copy && A->FbVa != NULL) {
            if (c.Buf >= MTS_BUF_BACK && c.Buf - MTS_BUF_BACK < D->Backs) {
                RtlCopyMemory(A->FbVa, D->BackVa[c.Buf - MTS_BUF_BACK], A->FbSize);
            } else if (c.Buf == MTS_BUF_DIRECT && locked) {
                /* In place only in the framebuffer's own layout and size. */
                PUCHAR src = ReadView((MW_ALLOCATION *)(ULONG_PTR)c.Owner);
                if (src != NULL)
                    RtlCopyMemory(A->FbVa, src, A->FbSize);
            }
        }
        (void)MtdWaitBlank(A, D, KeGetCurrentIrql() < DISPATCH_LEVEL ? 40000 : MTD_SPIN_US);
    }
    (void)MwSynchronize(A, SyncToFb, &c);
    if (locked)
        ExReleaseFastMutex(&A->MmuLock);
}

/* iommu_mt6789.c's way to the framebuffer before OVL's ports change
 * (CopyLock held, MmuLock not). */
void MtdToFb(MW_ADAPTER *A, MW_MTDISP *D)
{
    ToFb(A, D, TRUE);
}

/* ---- the resources ---- */

static BOOLEAN Clocked(MW_MTDISP *D, ULONG Block)
{
    if (Blocks[Block].Cg == 0 || D->Blk[MTD_MMSYS] == NULL)
        return TRUE;
    return (MtdR(D->Blk[MTD_MMSYS], MMSYS_CG_CON0) & Blocks[Block].Cg) == 0;
}

BOOLEAN MtdDsiClocked(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;
    return D != NULL && Clocked(D, MTD_DSI);
}

/* Every block in use still has its clock. */
static BOOLEAN AllClocked(MW_MTDISP *D)
{
    for (ULONG b = 0; b < MTD_BLOCKS; b++)
        if (D->Blk[b] != NULL && !Clocked(D, b))
            return FALSE;
    return TRUE;
}

/* GPU0's memory ranges that hold display blocks are mapped; a block is
 * known by its address, never by its place in the list. */
static void MapBlocks(MW_ADAPTER *A, MW_MTDISP *D)
{
    DXGK_DEVICE_INFO info;
    PCM_RESOURCE_LIST list;

    if (!NT_SUCCESS(A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info)))
        return;
    list = info.TranslatedResourceList;
    for (ULONG l = 0; list != NULL && l < list->Count; l++) {
        PCM_PARTIAL_RESOURCE_LIST p = &list->List[l].PartialResourceList;
        for (ULONG i = 0; i < p->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &p->PartialDescriptors[i];
            ULONG64 start, len;
            ULONG want = 0;
            PUCHAR va;

            if (d->Type == CmResourceTypeInterrupt) {
                if (D->Irqs < MTD_IRQS)
                    D->IrqVector[D->Irqs] = d->u.Interrupt.Vector;
                D->Irqs++;
                if (d->u.Interrupt.Vector == MTD_GSIV_DSI0 || d->u.Interrupt.Level == MTD_GSIV_DSI0)
                    D->DsiIrq = TRUE;
                continue;
            }
            if (d->Type != CmResourceTypeMemory)
                continue;
            start = (ULONG64)d->u.Memory.Start.QuadPart;
            len = d->u.Memory.Length;
            for (ULONG b = 0; b < MTD_BLOCKS; b++)
                if (D->Blk[b] == NULL && Blocks[b].Pa >= start && Blocks[b].Pa + MTD_BLOCK_SIZE <= start + len)
                    want |= 1u << b;
            if (want == 0 || D->Maps == MTD_MAPS)
                continue;
            va = (PUCHAR)MmMapIoSpaceEx(d->u.Memory.Start, (SIZE_T)len, PAGE_READWRITE | PAGE_NOCACHE);
            if (va == NULL)
                continue;
            D->MapVa[D->Maps] = va;
            D->MapLen[D->Maps] = (SIZE_T)len;
            D->Maps++;
            for (ULONG b = 0; b < MTD_BLOCKS; b++) {
                if (want & (1u << b)) {
                    D->Blk[b] = va + (Blocks[b].Pa - start);
                    D->Have |= 1u << b;
                }
            }
        }
    }
    /* A block whose clock is gated is never read: the bus would hang. */
    for (ULONG b = 0; b < MTD_BLOCKS; b++) {
        if (D->Blk[b] != NULL && !Clocked(D, b)) {
            D->Blk[b] = NULL;
            D->Have &= ~(1u << b);
        }
    }
    MwMt6789Rec(A, MT_STEP_SCAN_RESOURCES, STATUS_SUCCESS, D->Have, D->Irqs | (D->DsiIrq ? 0x10000u : 0),
                D->Irqs != 0 ? D->IrqVector[0] : 0, D->Irqs != 0 ? D->IrqVector[min(D->Irqs, MTD_IRQS) - 1] : 0);
}

static void Unmap(MW_MTDISP *D)
{
    for (ULONG i = 0; i < D->Maps; i++)
        MmUnmapIoSpace(D->MapVa[i], D->MapLen[i]);
    D->Maps = 0;
    RtlZeroMemory(D->Blk, sizeof(D->Blk));
    D->Ovl = NULL;
}

/* ---- the checks ---- */

/* The OVL layer that is on and reads the framebuffer: OVL0's four, then
 * OVL0_2L's two. */
static ULONG FindLayer(MW_ADAPTER *A, MW_MTDISP *D)
{
    ULONG fb = A->Fb.PhysicAddress.LowPart;

    if (A->Fb.PhysicAddress.HighPart != 0)
        return MTD_WHY_FB_HIGH;
    if (D->Blk[MTD_OVL] == NULL && D->Blk[MTD_OVL2L] == NULL)
        return MTD_WHY_NO_OVL;
    for (ULONG o = 0; o < 2; o++) {
        PUCHAR ovl = D->Blk[o == 0 ? MTD_OVL : MTD_OVL2L];
        ULONG layers = o == 0 ? OVL0_LAYERS : OVL0_2L_LAYERS, src;

        if (ovl == NULL)
            continue;
        src = MtdR(ovl, OVL_SRC_CON);
        for (ULONG n = 0; n < layers; n++) {
            if (!(src & (1u << n)) || MtdR(ovl, OVL_L_ADDR(n)) != fb)
                continue;
            D->Ovl = ovl;
            D->OvlIndex = o;
            D->Layer = n;
            D->OvlEn = MtdR(ovl, OVL_EN);
            D->LayerCon = MtdR(ovl, OVL_L_CON(n));
            D->LayerPitch = MtdR(ovl, OVL_L_PITCH(n));
            MwMt6789Rec(A, MT_STEP_SCAN_FIND, STATUS_SUCCESS, o | n << 4 | src << 8, D->OvlEn, D->LayerCon,
                        D->LayerPitch);
            return 0;
        }
    }
    {
        PUCHAR ovl = OvlAny(D) != NULL ? OvlAny(D) : D->Blk[MTD_OVL2L];
        MwMt6789Rec(A, MT_STEP_SCAN_FIND, STATUS_NOT_FOUND, MtdR(ovl, OVL_SRC_CON) << 8, MtdR(ovl, OVL_EN),
                    MtdR(ovl, OVL_L_ADDR(0)), MtdR(ovl, OVL_L_ADDR(1)));
    }
    return MTD_WHY_NO_LAYER;
}

/* The layer, RDMA0 and DSI0 as the switch of the address needs them, and
 * OVL's state machine read as fetching and as waiting within 50 ms. */
static ULONG Check(MW_ADAPTER *A, MW_MTDISP *D)
{
    ULONG wh = A->Fb.Height << 16 | A->Fb.Width, rdma = ~0u, mode = ~0u, seen = 0, maxRow = 0;
    ULONG why = 0;

    if (!(D->OvlEn & OVL_EN_ON))
        why = MTD_WHY_NO_LAYER;
    else if (!(D->OvlEn & OVL_EN_BYPASS_SHADOW))
        why = MTD_WHY_SHADOW;
    else if (D->LayerCon & OVL_L_CON_FLIPS)
        why = MTD_WHY_FLIPPED;
    else if ((D->LayerPitch & 0xFFFFu) != A->Fb.Pitch || MtdR(D->Ovl, OVL_L_SRC_SIZE(D->Layer)) != wh ||
             MtdR(D->Ovl, OVL_ROI_SIZE) != wh || MtdR(D->Ovl, OVL_L_SRC_SIZE(D->Layer) + 4) != 0)
        why = MTD_WHY_LAYOUT;       /* + 4: the layer's offset, 0 for the whole screen */
    if (why == 0 && D->Blk[MTD_RDMA] != NULL) {
        rdma = MtdR(D->Blk[MTD_RDMA], RDMA_GLOBAL_CON);
        if ((rdma & 3u) != 1u)
            why = MTD_WHY_RDMA;
    }
    if (why == 0 && D->Blk[MTD_DSI] != NULL) {
        mode = MtdR(D->Blk[MTD_DSI], DSI_MODE_CTRL);
        if ((mode & 3u) == 0)
            why = MTD_WHY_DSI_CMD;
    }
    if (why == 0) {
        ULONG64 end = Now() + 500000;
        do {
            ULONG f = OVL_FSM(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG));
            seen |= f;
            if (f == OVL_FSM_ENG_ACT) {
                ULONG row = OVL_ROW(MtdR(D->Ovl, OVL_ADDCON_DBG));
                if (row > maxRow)
                    maxRow = row;
            }
            if ((seen & OVL_FSM_ENG_ACT) && (seen & OVL_FSM_WAIT_SOF) && maxRow > MTS_EDGE_ROWS)
                break;
            KeStallExecutionProcessor(50);
        } while (Now() < end);
        D->FsmSeen = seen;
        if (!(seen & OVL_FSM_ENG_ACT) || !(seen & OVL_FSM_WAIT_SOF) || maxRow <= MTS_EDGE_ROWS ||
            maxRow > A->Fb.Height)
            why = MTD_WHY_FSM;
    }
    MwMt6789Rec(A, MT_STEP_SCAN_CHECK, why == 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED, why, rdma, mode,
                (seen & 0xFFFFu) | maxRow << 16);
    return why;
}

/* The panel's lines a frame: DSI0's vertical timing if it is mapped and
 * agrees with the framebuffer, else the mode's. */
static void StartPhase(MW_ADAPTER *A, MW_MTDISP *D)
{
    ULONG act = A->Fb.Height, total = 0, vsavbp = 0;

    if (D->Blk[MTD_DSI] != NULL) {
        ULONG vsa = MtdR(D->Blk[MTD_DSI], DSI_VSA_NL) & 0x7FFFu;
        ULONG vbp = MtdR(D->Blk[MTD_DSI], DSI_VBP_NL) & 0x7FFFu;
        ULONG vfp = MtdR(D->Blk[MTD_DSI], DSI_VFP_NL) & 0x7FFFu;
        ULONG vact = MtdR(D->Blk[MTD_DSI], DSI_VACT_NL) & 0x7FFFu;
        if (vact == act && vsa + vbp + vfp > 0 && vsa + vbp + vfp < act) {
            total = act + vsa + vbp + vfp;
            vsavbp = vsa + vbp;
        }
    }
    if (total == 0 && A->TimingTotalH > act && A->TimingTotalH < act * 2)
        total = A->TimingTotalH;
    if (total == 0)
        total = act + act / 5;
    D->Active = act;
    D->Total = total;
    D->VsaVbp = vsavbp;
    /* The next start of frame is at the vertical sync: VSA and VBP before
     * the next row 0, and RDMA0's buffer a few rows more; unknown, half
     * the blank. */
    D->LeadRows = vsavbp != 0 ? vsavbp + 16 : (total - act) / 2;
    MtsPhaseInit(&D->Ph, act, total,
                 (mts_s64)MwVsyncChoose(0, 0, 0, A->TimingPixelRate, A->TimingTotalW, A->TimingTotalH));
}

static void FreeBacks(MW_MTDISP *D)
{
    for (ULONG i = 0; i < MTS_BACK_MAX; i++) {
        if (D->BackVa[i] != NULL)
            MmFreeContiguousMemorySpecifyCache(D->BackVa[i], D->BackBytes, MmWriteCombined);
        D->BackVa[i] = NULL;
    }
    D->Backs = 0;
}

/* Three back buffers, or two: write-combined as the framebuffer is, below
 * 4 GB, each in one piece. */
static ULONG AllocBacks(MW_ADAPTER *A, MW_MTDISP *D)
{
    PHYSICAL_ADDRESS lo, hi, none;

    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)(MTD_PA_LIMIT - 1);
    none.QuadPart = 0;
    D->BackBytes = ROUND_TO_PAGES(A->FbSize);
    for (ULONG i = 0; i < 3; i++) {
        PUCHAR va = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(D->BackBytes, lo, hi, none, MmWriteCombined);
        if (va == NULL)
            break;
        D->BackVa[i] = va;
        D->BackPa[i] = MmGetPhysicalAddress(va);
        D->Backs++;
    }
    MwMt6789Rec(A, MT_STEP_SCAN_BUFFERS, D->Backs >= 2 ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES, D->Backs,
                (ULONG)D->BackBytes, D->Backs != 0 ? D->BackPa[0].LowPart : 0,
                D->Backs != 0 ? D->BackPa[D->Backs - 1].LowPart : 0);
    if (D->Backs < 2) {
        FreeBacks(D);
        return MTD_WHY_BUFFERS;
    }
    return 0;
}

static void RecMode(MW_ADAPTER *A, MW_MTDISP *D)
{
    MwMt6789Rec(A, MT_STEP_SCAN_MODE, STATUS_SUCCESS, (ULONG)D->Mode, D->Why, D->Setting | D->Have << 8,
                D->Total | D->Active << 16);
}

/* ---- DSI0's frame done (2b) ---- */

static BOOLEAN SyncIrqOn(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;
    PUCHAR dsi = D->Blk[MTD_DSI];

    MtdW(dsi, DSI_INTSTA, ~DSI_INT_FRAME_DONE);
    MtdW(dsi, DSI_INTEN, DSI_INT_FRAME_DONE);
    D->DsiIrqOn = TRUE;
    D->IrqProbe = TRUE;
    D->IrqParked = FALSE;
    D->SkipPeriod = FALSE;
    D->ProbeTicks = 0;
    D->FrameDones = 0;
    D->FrameDoneN = 0;
    D->FrameDoneSum = 0;
    D->LastFrameDone = 0;
    D->SilentTicks = 0;
    return TRUE;
}

/* FRAME_DONE off; 2b becomes 2a. */
static BOOLEAN SyncIrqOff(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;

    if (D->DsiIrqOn && D->Blk[MTD_DSI] != NULL) {
        MtdW(D->Blk[MTD_DSI], DSI_INTEN, 0);
        MtdW(D->Blk[MTD_DSI], DSI_INTSTA, ~DSI_INT_FRAME_DONE);
    }
    D->DsiIrqOn = FALSE;
    D->IrqProbe = FALSE;
    D->IrqParked = FALSE;
    if (D->Mode == MTD_MODE_FRAMEDONE)
        D->Mode = MTD_MODE_BLANK;
    return TRUE;
}

/* FRAME_DONE again after a park (MwScanIsr): a vsync is wanted again, or
 * a frame waits for its blank. Under the interrupt's lock. */
static BOOLEAN SyncUnpark(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;

    if (D->IrqParked && D->DsiIrqOn && !D->Paused) {
        MtdW(D->Blk[MTD_DSI], DSI_INTSTA, ~DSI_INT_FRAME_DONE);
        MtdW(D->Blk[MTD_DSI], DSI_INTEN, DSI_INT_FRAME_DONE);
        D->LastFrameDone = Now();
        D->SkipPeriod = TRUE;
    }
    D->IrqParked = FALSE;
    return TRUE;
}

static BOOLEAN SyncIrqConfirmed(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;

    D->IrqProbe = FALSE;
    if (D->DsiIrqOn && D->Mode == MTD_MODE_BLANK)
        D->Mode = MTD_MODE_FRAMEDONE;
    return TRUE;
}

static ULONG FrameDoneMilliHz(MW_MTDISP *D)
{
    if (D->FrameDoneN == 0 || D->FrameDoneSum == 0)
        return 0;
    return (ULONG)(10000000ull * 1000ull * D->FrameDoneN / D->FrameDoneSum);
}

/* Enabled at the start, if GPU0 has the interrupt: only FRAME_DONE, and
 * whatever the firmware left enabled off first, since GSIV 333 is level
 * triggered and only this driver acknowledges it. */
static void IrqStart(MW_ADAPTER *A, MW_MTDISP *D)
{
    PUCHAR dsi = D->Blk[MTD_DSI];

    if (!D->DsiIrq || dsi == NULL) {
        if (D->Mode == MTD_MODE_BLANK && D->Setting == 1)
            D->Why = MTD_WHY_NO_IRQ;
        return;
    }
    MtdW(dsi, DSI_INTEN, 0);
    MtdW(dsi, DSI_INTSTA, ~DSI_INT_FRAME_DONE);
    if (D->Mode != MTD_MODE_BLANK || D->Setting == 2)
        return;
    (void)MwSynchronize(A, SyncIrqOn, D);
    MwMt6789Rec(A, MT_STEP_SCAN_IRQ, STATUS_SUCCESS, 1, 0, MtdR(dsi, DSI_INTEN), 0);
}

/* At each tick while FRAME_DONE is new: in 2b once it has arrived, off
 * again if it never does. */
static void IrqProbe(MW_ADAPTER *A, MW_MTDISP *D)
{
    if (D->FrameDones >= MTD_PROBE_DONES) {
        (void)MwSynchronize(A, SyncIrqConfirmed, D);
        MwMt6789Rec(A, MT_STEP_SCAN_IRQ, STATUS_SUCCESS, 2, D->FrameDones, MtdR(D->Blk[MTD_DSI], DSI_INTEN),
                    FrameDoneMilliHz(D));
        RecMode(A, D);
    } else if (++D->ProbeTicks >= MTD_PROBE_TICKS) {
        (void)MwSynchronize(A, SyncIrqOff, D);
        D->Why = MTD_WHY_IRQ_SILENT;
        MwMt6789Rec(A, MT_STEP_SCAN_IRQ, STATUS_IO_TIMEOUT, 3, D->FrameDones, MtdR(D->Blk[MTD_DSI], DSI_INTSTA),
                    D->ProbeTicks);
    }
}

/* ---- start and stop ---- */

static BOOLEAN SyncDetach(PVOID Context)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Context;
    A->Mt.Disp = NULL;
    return TRUE;
}

static void FreeDisp(MW_MTDISP *D)
{
    FreeBacks(D);
    Unmap(D);
    ExFreePoolWithTag(D, MW_TAG);
}

/* Whether one of the status bits Bits came on since the last look; each is
 * cleared by a 0, as the stock ISRs do (mtk_disp_rdma.c, mtk_dsi.c). */
static BOOLEAN Took(PUCHAR Blk, ULONG Reg, ULONG Bits)
{
    ULONG sta = Blk != NULL ? MtdR(Blk, Reg) & Bits : 0;

    if (sta != 0)
        MtdW(Blk, Reg, ~sta);
    return sta != 0;
}

/* RDMA0's and DSI0's counted; TRUE if OVL had one. Under the interrupt's
 * lock: DSI0's status is also the ISR's. */
static BOOLEAN Underruns(MW_MTDISP *D)
{
    D->RdmaUnderruns += Took(D->Blk[MTD_RDMA], RDMA_INT_STATUS, RDMA_INT_UNDERRUN);
    D->DsiUnderruns += Took(D->Blk[MTD_DSI], DSI_INTSTA, DSI_INT_UNDERRUN);
    return Took(D->Ovl, OVL_INTSTA, OVL_INT_FME_UND);
}

static ULONG UnderrunLooks(const MW_MTDISP *D)
{
    return D->Underflows + D->RdmaUnderruns + D->DsiUnderruns;
}

/* The flips not shown and the underruns, if any: at the stop, and as the
 * underruns grow (MwScanCheck), since a shutdown stops nothing. */
static void RecSums(MW_ADAPTER *A, const MW_MTDISP *D)
{
    ULONG refused = (ULONG)A->Mt.FlipRefused;

    if ((refused | UnderrunLooks(D)) != 0)
        MwMt6789Rec(A, MT_STEP_SCAN_FLIP, STATUS_SUCCESS, MTD_FLIP_EV_SUMS, refused, D->Underflows,
                    (D->RdmaUnderruns & 0xFFFFu) | D->DsiUnderruns << 16);
}

/* StartDevice, the framebuffer mapped (display.c MwDisplayStart). */
void MwScanStart(MW_ADAPTER *A)
{
    MW_MTDISP *D;
    ULONG why;

    A->ScanReady = FALSE;
    A->ScanPaging = FALSE;
    A->ScanShowing = FALSE;
    A->ScanOn = 0;
    A->VopVa = NULL;
    A->ScanTables = NULL;
    A->ScanTablesPa.QuadPart = 0;
    for (ULONG i = 0; i < MW_SCAN_SLOTS; i++)
        A->ScanSlot[i] = NULL;
    if (A->Mt.Disp != NULL)
        MwScanStop(A);
    D = (MW_MTDISP *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*D), MW_TAG);
    if (D == NULL) {
        A->ScanSetting = FALSE;
        MwLog(A, L"ScanOutAtStart", 0);
        return;
    }
    MtdIoInit(A, D);
    /* Keep LK's panel address fixed for the T70 display trial. GPU
     * rendering stays enabled. Explicit ScanOut=1 (2b or 2a) and 2
     * (2a) still select the OVL paths. */
    D->Setting = MwSetting(A, L"ScanOut", 0);
    A->ScanSetting = D->Setting != 0;
    D->TakenSeq = A->FlipSeq;
    D->Mode = MTD_MODE_COPY;
    /* The first touch of the display's blocks, to RecMode's entry below: one
     * that stops the bus is what the start guard finds (mt6789.h). */
    MwMt6789Rec(A, MT_STEP_BEGIN | MT_STEP_SCAN_MODE, STATUS_PENDING, 0, 0, 0, 0);
    MapBlocks(A, D);
    why = FindLayer(A, D);
    if (why == 0)
        why = Check(A, D);
    if (why == 0 && D->Setting == 0)
        why = MTD_WHY_SETTING;
    if (why == 0 && (A->FbVa == NULL || A->CopyThread == NULL))
        why = MTD_WHY_NO_MEMORY;
    if (why == 0)
        why = AllocBacks(A, D);
    if (why == 0) {
        mts_u64 pa[MTS_BACK_MAX];
        for (ULONG i = 0; i < D->Backs; i++)
            pa[i] = (mts_u64)D->BackPa[i].QuadPart;
        StartPhase(A, D);
        MtsFlipsInit(&D->F, A->Fb.PhysicAddress.LowPart, pa, D->Backs, D->TakenSeq);
        (void)Underruns(D);         /* the firmware's own are not counted */
        D->RdmaUnderruns = D->DsiUnderruns = 0;
        D->Mode = MTD_MODE_BLANK;
        MtdIoStart(A, D);
    }
    D->Why = why;
    MtdColorStart(A, D);
    KeMemoryBarrier();
    A->Mt.Disp = D;
    A->ScanReady = D->Mode != MTD_MODE_COPY;
    A->ScanOn = D->Mode != MTD_MODE_COPY;
    IrqStart(A, D);
    RecMode(A, D);
    MtdIoWatch(A, D);
    MwLog(A, L"ScanOutAtStart", (ULONG)D->Mode | why << 8);
}

/* The stop: OVL reads the framebuffer again, which display.c has cleared,
 * as the next owner (the firmware's, the basic display driver) expects, the
 * interrupt is off, the colour blocks as they were found, also when the
 * stop comes out of D0. PASSIVE_LEVEL, the copy thread and the vsync
 * already stopped (MwAdapterStop). */
void MwScanStop(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;

    A->ScanReady = FALSE;
    A->ScanOn = 0;
    A->ScanShowing = FALSE;
    if (D == NULL)
        return;
    MtdIoQuiet(A, D);
    if (D->Mode != MTD_MODE_COPY && !D->Paused && !D->Bugcheck) {
        LARGE_INTEGER frames;
        ToFb(A, D, FALSE);
        frames.QuadPart = -400000;      /* 40 ms: OVL has read its last frame from a back buffer */
        KeDelayExecutionThread(KernelMode, FALSE, &frames);
    }
    if (!D->Bugcheck)
        MtdIoStop(A, D);
    if (!D->Paused)
        (void)MwSynchronize(A, SyncIrqOff, D);
    D->Mode = MTD_MODE_COPY;
    D->Paused = D->Paused && !AllClocked(D);
    MtdColorStop(A, D);
    MwMt6789Rec(A, MT_STEP_SCAN_STOP, STATUS_SUCCESS, D->F.Latches, D->Copies,
                (D->F.Deferred & 0xFFFFu) | D->LateLatch << 16, (D->Direct & 0xFFFFu) | D->CopyStale << 16);
    RecSums(A, D);
    (void)MwSynchronize(A, SyncDetach, A);
    FreeDisp(D);
}

/* ---- the flips ---- */

/* The primary read in place: c->Result 1 once queued, 0 if its address is
 * not one OVL may read now (it is copied then). */
static BOOLEAN SyncQueueDirect(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;

    if (!MtiReadable(&D->Io, (mts_u64)(ULONG_PTR)c->P, c->P->ScanIova)) {
        D->IoRefused++;
        c->Result = 0;
        return TRUE;
    }
    c->Result = 1;
    MtsQueueDirect(&D->F, c->P->ScanIova, c->Addr, c->Seq, (mts_u64)(ULONG_PTR)c->P, c->Tick);
    if (MtsOlder(D->TakenSeq, c->Seq))
        D->TakenSeq = c->Seq;
    D->Direct++;
    return SyncUnpark(D);
}

/* SetVidPnSourceAddress, at DIRQL for an MMIO flip (display.c): TRUE when
 * a scan mode takes the flip. A primary OVL can read in place is queued
 * for the next blank; what is left for the copy thread (Work) is done as
 * soon as the DPC wakes it. */
BOOLEAN MwScanQueue(MW_ADAPTER *A, MW_ALLOCATION *P, LONG Seq)
{
    MW_MTDISP *D = A->Mt.Disp;
    BOOLEAN mine = MwScanUsable(A, P);

    if (mine && P->ScanIova != 0 && MwFlipDegrees(A, P) == 0) {
        MTD_CTX c;
        RtlZeroMemory(&c, sizeof(c));
        c.A = A;
        c.D = D;
        c.P = P;
        c.Seq = Seq;
        c.Addr = (ULONG64)A->ScanAddr.QuadPart;
        c.Tick = A->FlipTick;
        (void)MwSynchronize(A, SyncQueueDirect, &c);
        if (c.Result) {
            A->FlipsScanned++;
            A->LastPath = 1;
            A->CopyBytesAvoided += (ULONG64)(P->Pitch ? P->Pitch : P->Width * 4) * P->Height;
        }
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL)
        Wake(A, D);
    else if (Work(A, D))
        A->Dxgk.DxgkCbQueueDpc(A->Dxgk.DeviceHandle);
    return mine;
}

/* Whether the scan-out shows the flip's allocation at all, in place or
 * copied (MtsFlipWhy): W, H and Pitch as the copy takes them. */
static ULONG FlipWhy(const MW_ADAPTER *A, const MW_ALLOCATION *P, UINT *W, UINT *H, ULONG *Pitch)
{
    *W = P->Width ? P->Width : A->Fb.Width;
    *H = P->Height ? P->Height : A->Fb.Height;
    *Pitch = P->Pitch ? P->Pitch : *W * 4;
    return MtsFlipWhy((mts_u32)P->Format, *W, *H, *Pitch, (mts_u64)P->Size);
}

/* A flip not shown: counted, and recorded for the first few and then every
 * 64th (SCAN_FLIP 1). IRQL up to DISPATCH_LEVEL. */
static void Refused(MW_ADAPTER *A, ULONG Why, ULONG Format, ULONG Shape, ULONG Pitch)
{
    ULONG n = (ULONG)InterlockedIncrement(&A->Mt.FlipRefused);

    A->FlipCopySkips++;
    if (n <= MTD_FLIP_REC_FIRST || n % 64 == 0)
        MwMt6789Rec(A, MT_STEP_SCAN_FLIP, STATUS_NOT_SUPPORTED, MTD_FLIP_EV_REFUSED | Why << 8 | (n & 0xFFFFu) << 16,
                    Format, Shape, Pitch);
}

/* Mode 0's copy into the framebuffer (command.c ShowPrimary, also for
 * HDMI): the same allocations are shown as in modes 2a and 2b, and the
 * rest not at all. Any IRQL up to DISPATCH_LEVEL. */
BOOLEAN MwScanShowable(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UINT w, h;
    ULONG pitch, why = FlipWhy(A, P, &w, &h, &pitch);

    if (why == MTS_FLIP_OK)
        return TRUE;
    Refused(A, why, (ULONG)P->Format, (w & 0xFFFFu) | h << 16, pitch);
    return FALSE;
}

/* The newest flip and what to do with it, in one piece against
 * SetVidPnSourceAddress. */
static BOOLEAN SyncSnap(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_ADAPTER *A = c->A;
    MW_MTDISP *D = c->D;
    MTS_FRAME done;
    UINT w = 0, h = 0;
    ULONG pitch = 0;

    c->Seq = A->FlipSeq;
    c->P = A->ScanAlloc;
    c->Addr = (ULONG64)A->ScanAddr.QuadPart;
    c->Tick = A->FlipTick;
    if (c->Seq == D->TakenSeq) {
        c->Result = MTD_SNAP_NOTHING;
        return TRUE;
    }
    c->Why = c->P != NULL ? FlipWhy(A, c->P, &w, &h, &pitch) : MTS_FLIP_OK;
    if (c->P == NULL || !A->SourceVisible || A->Stopping || c->Why != MTS_FLIP_OK) {
        /* Nothing to show, or nothing the scan-out can show (a direct flip
         * to an allocation of another format): the flip is done as it
         * stands, the picture unchanged. */
        RtlZeroMemory(&done, sizeof(done));
        done.Seq = c->Seq;
        done.FlipAddr = c->Addr;
        done.Tick = c->Tick;
        done.Buf = D->F.Shown.Buf;
        ReportShown(A, &done);
        D->TakenSeq = c->Seq;
        c->Result = MTD_SNAP_DONE;
        if (c->P != NULL && c->Why != MTS_FLIP_OK) {
            c->Format = (ULONG)c->P->Format;
            c->Shape = (w & 0xFFFFu) | h << 16;
            c->Pitch = pitch;
            c->Result = MTD_SNAP_REFUSED;
        }
        return TRUE;
    }
    if (c->P->ScanIova != 0 && MwFlipDegrees(A, c->P) == 0) {
        (void)SyncQueueDirect(c);
        if (c->Result) {
            c->Result = MTD_SNAP_DONE;
            return TRUE;
        }
    }
    c->Idx = MtsPickBack(&D->F);
    c->Result = c->Idx == MTS_NO_BACK ? MTD_SNAP_NO_BACK : MTD_SNAP_COPY;
    return TRUE;
}

static BOOLEAN SyncFilled(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;

    c->Result = MtsFilled(&D->F, c->Idx, c->Addr, c->Seq, c->Tick);
    if (MtsOlder(D->TakenSeq, c->Seq))
        D->TakenSeq = c->Seq;
    return SyncUnpark(D);
}

/* A copy that could not be made: the buffer is free again and the flip is
 * done as it stands, as ShowPrimary's skips are. */
static BOOLEAN SyncAbandon(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;
    MTS_FRAME done;

    MtsFillAbandon(&D->F, c->Idx);
    RtlZeroMemory(&done, sizeof(done));
    done.Seq = c->Seq;
    done.FlipAddr = c->Addr;
    done.Tick = c->Tick;
    done.Buf = D->F.Shown.Buf;
    if (MtsOlder(D->TakenSeq, c->Seq)) {
        D->TakenSeq = c->Seq;
        ReportShown(c->A, &done);
    }
    return TRUE;
}

static BOOLEAN SyncCopyMode(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;

    (void)SyncIrqOff(D);
    D->Mode = MTD_MODE_COPY;
    return TRUE;
}

/* Copying from here on: the picture on the screen into the framebuffer,
 * OVL there in a blank, the interrupt off. The copy thread, PASSIVE_LEVEL,
 * CopyLock held; it then copies the newest flip into the framebuffer as
 * mode 0 does. */
static void Fallback(MW_ADAPTER *A, MW_MTDISP *D)
{
    LONG why = InterlockedExchange(&D->WantFallback, 0);
    LONG from = D->Mode;

    if (from == MTD_MODE_COPY)
        return;
    ToFb(A, D, TRUE);
    (void)MwSynchronize(A, SyncCopyMode, D);
    D->Why = (ULONG)why;
    D->Fallbacks++;
    A->ScanOn = 0;
    MtdIoFallback(A, D);
    MwMt6789Rec(A, MT_STEP_SCAN_FALLBACK, STATUS_UNSUCCESSFUL, (ULONG)why, (ULONG)from, D->F.Latches,
                D->F.Deferred);
    RecMode(A, D);
}

/* The newest flip into a free back buffer, turned as MwFlipDegrees says,
 * to be shown from the next blank. FALSE: none is free before that. */
static BOOLEAN CopyNewest(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_CTX c;
    MW_ALLOCATION *p;
    PUCHAR src;
    UINT deg, w, h;
    ULONG rp, how;
    ULONG64 t0;
    BOOLEAN ok;

    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    (void)MwSynchronize(A, SyncSnap, &c);
    if (c.Result == MTD_SNAP_NO_BACK) {
        D->CopyNoBack++;
        return FALSE;
    }
    if (c.Result == MTD_SNAP_REFUSED) {
        Refused(A, c.Why, c.Format, c.Shape, c.Pitch);
        return TRUE;
    }
    if (c.Result != MTD_SNAP_COPY)
        return TRUE;
    p = c.P;
    t0 = MwTick();
    deg = MwFlipDegrees(A, p);
    w = p->Width ? p->Width : A->Fb.Width;
    h = p->Height ? p->Height : A->Fb.Height;
    rp = p->Pitch ? p->Pitch : w * 4;
    src = ReadView(p);
    ok = src != NULL && rp >= w * 4 && (SIZE_T)rp * h <= p->Size &&
         MtsFrameCopy(deg, D->BackVa[c.Idx], (long)A->Fb.Pitch, A->Fb.Width, A->Fb.Height, src, (long)rp, w, h);
    if (!ok) {
        D->CopySkips++;
        A->FlipCopySkips++;
        (void)MwSynchronize(A, SyncAbandon, &c);
        return TRUE;
    }
    /* The write-combined stores in memory before OVL is pointed there. */
    MkStoreBarrier();
    (void)MwSynchronize(A, SyncFilled, &c);
    if (c.Result == 0)
        D->CopyStale++;
    D->Copies++;
    A->FlipCopies++;
    A->ShownAlloc = p;
    A->LastPath = deg != 0 ? 3 : 2;
    if (deg != 0)
        A->RotFlipCopies++;
    MwTickAdd(&A->FlipCopyTicks, &A->FlipCopyMaxTicks, t0);
    MwTickAdd(&D->CopyTicks, &D->CopyMaxTicks, t0);
    how = deg != 0 ? 2u : 1u;
    if (deg != D->LastRot || how != D->LastRotHow) {
        D->LastRot = deg;
        D->LastRotHow = how;
        MwMt6789Rec(A, MT_STEP_SCAN_ROTATE, STATUS_SUCCESS, deg, how, w << 16 | (h & 0xFFFFu), A->RotDeg);
    }
    return TRUE;
}

/* ---- the blank ---- */

/* Under the interrupt's lock: the frame waiting goes on the screen if OVL
 * is in the blank. */
static BOOLEAN SyncLatch(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;
    mts_u64 pa = 0, old;
    ULONG flow;

    if (D->Bugcheck || D->Paused || D->Mode == MTD_MODE_COPY) {
        c->Result = MTS_LATCH_NOTHING;
        return TRUE;
    }
    flow = MtdR(D->Ovl, OVL_FLOW_CTRL_DBG);
    old = D->F.Shown.Pa;
    c->Result = MtsLatch(&D->F, c->AnyTime || BlankAt(D, flow, Now()), &pa);
    if (c->Result == MTS_LATCH_WRITE) {
        MtdW(D->Ovl, OVL_L_ADDR(D->Layer), (ULONG)pa);
        MtiShownMoved(&D->Io, old, pa, Now());
        /* OVL started the next frame meanwhile: that frame may be torn. */
        if (!FsmWaiting(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG)))
            D->LateLatch++;
    }
    if (c->Result == MTS_LATCH_WRITE || c->Result == MTS_LATCH_SAME)
        ReportShown(c->A, &D->F.Shown);
    return TRUE;
}

/* 2a's switch while no tick makes it (Untimed), in a blank if one comes
 * within two frames, as ToFb's. The copy thread. */
static void LatchUntimed(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_CTX c;

    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    c.AnyTime = !MtdWaitBlank(A, D, 40000);
    (void)MwSynchronize(A, SyncLatch, &c);
}

/* The copy thread's work in 2a and 2b (command.c CopyThread, CopyLock
 * held). FALSE: mode 0, the copy into the framebuffer as before. The frame
 * just copied is switched to here as well if no tick is to do it, and with
 * the vsync off none wakes the thread again for a flip that came during the
 * copy: it goes on until nothing is left. */
BOOLEAN MwScanCopy(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;

    do {
        if (D == NULL || D->Paused || D->Bugcheck)
            return FALSE;
        if (D->WantFallback != 0)
            Fallback(A, D);
        if (D->Mode == MTD_MODE_COPY)
            return FALSE;
        if (Untimed(A, D))
            LatchUntimed(A, D);
        else if (!CopyNewest(A, D))
            break;
    } while (Untimed(A, D) || (!A->VsyncOn && Work(A, D)));
    return TRUE;
}

/* The DPC (adapter.c): a flip taken at DIRQL, or a blank passed, wakes
 * the copy thread. */
void MwScanDpc(MW_ADAPTER *A)
{
    Wake(A, A->Mt.Disp);
}

/* A phase sample from OVL's line counter; OVL_FLOW_CTRL_DBG as read, and
 * *T1 when. */
static ULONG SamplePhase(MW_MTDISP *D, ULONG64 *T1)
{
    ULONG64 t0, t1;
    ULONG flow, addcon;

    t0 = Now();
    flow = MtdR(D->Ovl, OVL_FLOW_CTRL_DBG);
    addcon = MtdR(D->Ovl, OVL_ADDCON_DBG);
    t1 = Now();
    /* Two reads 20 us apart or more were interrupted: no sample. */
    if (t1 - t0 < 200 && OVL_FSM(flow) == OVL_FSM_ENG_ACT)
        (void)MtsPhaseSample(&D->Ph, (mts_s64)((t0 + t1) / 2), OVL_ROW(addcon));
    else
        D->Ph.Skipped++;
    *T1 = t1;
    return flow;
}

/* 2a's tick inside the picture (MwScanAim), from the vsync timer at
 * DISPATCH_LEVEL before anything else of the tick (command.c VsyncDpc):
 * only a phase sample. No latch and no vsync: the frame's tick in the
 * blank, which comes next, does both. TRUE when this tick was one. */
BOOLEAN MwScanSample(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;
    ULONG64 t1 = 0;

    if (D == NULL || D->WantFallback != 0 || D->Mode != MTD_MODE_BLANK || D->Paused || D->Bugcheck ||
        !D->SampleNext || !D->Ph.Locked)
        return FALSE;
    D->SampleTicks++;
    (void)SamplePhase(D, &t1);
    return TRUE;
}

/* 2a's tick in the blank: a phase sample (a row in the picture if the
 * phase moved), a short wait for the blank when a frame waits and the
 * blank is near, the latch. */
static void Tick2a(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_CTX c;
    ULONG64 t1 = 0;
    ULONG flow;

    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    flow = SamplePhase(D, &t1);
    if (D->F.Pending.Buf != MTS_BUF_NONE && !BlankAt(D, flow, t1) && D->Ph.Locked && !FsmWaiting(flow)) {
        mts_s64 open = MtsRowTime(&D->Ph, MtsFrameZero(&D->Ph, (mts_s64)t1), D->Active);
        if (open - (mts_s64)t1 < MTD_SPIN_US * 10) {
            ULONG us = 0;
            while (us < MTD_SPIN_US + 100 && !FsmWaiting(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG))) {
                KeStallExecutionProcessor(5);
                us += 5;
            }
            D->Spins++;
            D->SpinUs += us;
        }
    }
    (void)MwSynchronize(A, SyncLatch, &c);
    if (c.Result == MTS_LATCH_DEFER && A->SourceVisible) {
        if (++D->DeferStreak >= MTD_DEFER_LIMIT)
            WantFallback(A, D, MTD_WHY_DEFER);
    } else {
        D->DeferStreak = 0;
    }
    if (D->Ph.Locked && !D->LockRecorded) {
        D->LockRecorded = TRUE;
        MwMt6789Rec(A, MT_STEP_SCAN_LOCK, STATUS_SUCCESS, MtsMilliHz(&D->Ph), (ULONG)D->Ph.MaxResidual,
                    D->Ph.Samples, (D->Ph.Resets & 0xFFFFu) | D->Ph.Skipped << 16);
    }
}

/* The emulated vsync (command.c VsyncDpc), DISPATCH_LEVEL: LEGACY for
 * mode 0 (the copy into the framebuffer as before), VSYNC when this did
 * the tick's work and the vsync is to be reported, QUIET when the
 * interrupt reports it (2b). */
ULONG MwScanTick(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;

    if (D == NULL)
        return MW_SCAN_TICK_LEGACY;
    if (D->WantFallback != 0) {
        Wake(A, D);
        return D->Mode == MTD_MODE_COPY ? MW_SCAN_TICK_LEGACY : MW_SCAN_TICK_VSYNC;
    }
    if (D->Mode == MTD_MODE_COPY || D->Paused || D->Bugcheck)
        return MW_SCAN_TICK_LEGACY;
    D->Ticks++;
    /* The vsync DPC runs only while dxgkrnl wants vsyncs. */
    if (D->IrqParked)
        (void)MwSynchronize(A, SyncUnpark, D);
    if (D->IrqProbe)
        IrqProbe(A, D);
    if (D->Mode == MTD_MODE_FRAMEDONE) {
        ULONG64 now = Now(), frame = (ULONG64)(D->Ph.FrameQ8 >> 8);
        if (now - D->LastFrameDone <= frame * 5 / 2) {
            D->SilentTicks = 0;
            Wake(A, D);
            return MW_SCAN_TICK_QUIET;
        }
        /* Silent: this tick does 2a's work, and after enough of them while
         * OVL runs (not with the panel stopped, OVL idle) 2b is given up. */
        if (OVL_FSM(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG)) == OVL_FSM_IDLE)
            D->SilentTicks = 0;
        else if (A->SourceVisible && ++D->SilentTicks >= MTD_SILENT_TICKS) {
            (void)MwSynchronize(A, SyncIrqOff, D);
            D->Why = MTD_WHY_IRQ_STOPPED;
            MwMt6789Rec(A, MT_STEP_SCAN_IRQ, STATUS_IO_TIMEOUT, 4, D->FrameDones,
                        MtdR(D->Blk[MTD_DSI], DSI_INTSTA), FrameDoneMilliHz(D));
            RecMode(A, D);
        }
    }
    Tick2a(A, D);
    Wake(A, D);
    return MW_SCAN_TICK_VSYNC;
}

/* The next tick, as a delay from now in 100 ns (command.c VsyncExNext),
 * 0 to keep the mode's period. Locked, a tick is aimed MTD_AIM_ROWS into
 * every frame's blank, and in every MTD_SAMPLE_EVERY-th frame one more
 * before it at the middle of the picture, where OVL's row places the phase
 * again (MwScanSample) with half a picture to spare for a late timer or a
 * phase that moved; learning, ticks come an eighth of a frame later each
 * time, so that they do not all land in the blank, where the row says
 * nothing. The vsync reported is the panel's own rate once locked, an
 * eighth slower while learning. */
LONGLONG MwScanAim(MW_ADAPTER *A, LONGLONG Period)
{
    MW_MTDISP *D = A->Mt.Disp;
    mts_s64 now, row;
    BOOLEAN sample;

    if (D == NULL || D->Mode != MTD_MODE_BLANK || D->Paused || D->Bugcheck || Period <= 0)
        return 0;
    if (!D->Ph.Locked) {
        D->SampleNext = FALSE;
        /* Not learned after MTD_LEARN_TICKS: the mode's period, which the
         * panel's own drift moves through the frame more slowly. */
        if (++D->Unlocked > MTD_LEARN_TICKS)
            return 0;
        return Period + Period / 8;
    }
    D->Unlocked = 0;
    now = (mts_s64)Now();
    sample = (++D->AimedTicks % MTD_SAMPLE_EVERY) == 0;
    row = sample ? (mts_s64)D->Active / 2 : (mts_s64)D->Active + MTD_AIM_ROWS;
    D->SampleNext = sample;
    return (LONGLONG)(MtsAim(&D->Ph, now, row, MTD_LEAD) - now);
}

/* The ISR (adapter.c), DIRQL: DSI0's FRAME_DONE, the start of the vertical
 * front porch. OVL has read the whole frame: the frame waiting goes on the
 * screen, and the vsync is reported. Only FRAME_DONE is acknowledged; any
 * other source found enabled is disabled (a level interrupt nobody clears
 * would never stop). */
BOOLEAN MwScanIsr(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;
    PUCHAR dsi;
    ULONG en, sta;

    if (D == NULL || !D->DsiIrqOn || D->Paused)
        return FALSE;
    dsi = D->Blk[MTD_DSI];
    en = MtdR(dsi, DSI_INTEN);
    sta = MtdR(dsi, DSI_INTSTA);
    if ((sta & en) == 0)
        return FALSE;
    if (sta & en & ~DSI_INT_FRAME_DONE) {
        MtdW(dsi, DSI_INTEN, en & DSI_INT_FRAME_DONE);
        D->IrqOther++;
    }
    if (sta & en & DSI_INT_FRAME_DONE) {
        ULONG64 now = Now();
        MtdW(dsi, DSI_INTSTA, ~DSI_INT_FRAME_DONE);
        if (D->SkipPeriod) {
            D->SkipPeriod = FALSE;
        } else if (D->LastFrameDone != 0 && now - D->LastFrameDone < (ULONG64)MTS_FRAME_MAX) {
            D->FrameDoneSum += now - D->LastFrameDone;
            D->FrameDoneN++;
        }
        D->LastFrameDone = now;
        D->FrameDones++;
        if (D->Mode == MTD_MODE_FRAMEDONE && !D->Bugcheck) {
            mts_u64 pa = 0, old = D->F.Shown.Pa;
            int r = MtsLatch(&D->F, FsmWaiting(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG)), &pa);
            if (r == MTS_LATCH_WRITE) {
                MtdW(D->Ovl, OVL_L_ADDR(D->Layer), (ULONG)pa);
                MtiShownMoved(&D->Io, old, pa, now);
                if (!FsmWaiting(MtdR(D->Ovl, OVL_FLOW_CTRL_DBG)))
                    D->LateLatch++;
            }
            if (r == MTS_LATCH_WRITE || r == MTS_LATCH_SAME)
                ReportShown(A, &D->F.Shown);
            if (A->VsyncOn) {
                DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
                n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
                n.CrtcVsync.VidPnTargetId = A->Hdmi.ActiveTarget;
                n.CrtcVsync.PhysicalAddress = A->ShownAddr;
                MwRing(MW_RING_VSYNC, n.CrtcVsync.VidPnTargetId, (ULONG64)n.CrtcVsync.PhysicalAddress.QuadPart);
                A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
            }
            A->Dxgk.DxgkCbQueueDpc(A->Dxgk.DeviceHandle);
            /* dxgkrnl wants no vsync and nothing waits: masked until it
             * does (MwScanTick) or a frame waits (SyncQueueDirect,
             * SyncFilled), so that an idle desktop takes no interrupt a
             * frame. */
            if (!A->VsyncOn && D->F.Pending.Buf == MTS_BUF_NONE) {
                MtdW(dsi, DSI_INTEN, 0);
                D->IrqParked = TRUE;
            }
        }
    }
    return TRUE;
}

/* ---- health ---- */

static BOOLEAN SyncCheck(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;
    PUCHAR ovl = D->Ovl;
    ULONG keep = OVL_EN_ON | OVL_EN_BYPASS_SHADOW;

    if (D->Paused || D->Bugcheck || D->Mode == MTD_MODE_COPY)
        return TRUE;
    if (MtdR(ovl, OVL_L_ADDR(D->Layer)) != (ULONG)D->F.Shown.Pa) {
        if (++D->ReadbackBad >= 2)
            c->Why = MTD_WHY_READBACK;
    } else {
        D->ReadbackBad = 0;
    }
    if ((MtdR(ovl, OVL_EN) & keep) != (D->OvlEn & keep) || !(MtdR(ovl, OVL_SRC_CON) & (1u << D->Layer)) ||
        (MtdR(ovl, OVL_L_CON(D->Layer)) & OVL_L_CON_FLIPS) != (D->LayerCon & OVL_L_CON_FLIPS))
        c->Why = MTD_WHY_STATE;
    if (Underruns(D)) {
        D->Underflows++;
        if (++D->UnderflowChecks >= MTD_UNDERFLOW_CHECKS)
            c->Why = MTD_WHY_UNDERFLOW;
    } else {
        D->UnderflowChecks = 0;
    }
    return TRUE;
}

/* Every 8th vsync (command.c), DISPATCH_LEVEL: the layer still reads what
 * was written, is still on and as found, and OVL does not underflow at
 * every look; otherwise the copy thread goes to copying. Underruns of
 * RDMA0 and DSI0 behind it are only counted; every doubling of the looks
 * that found one is recorded. */
void MwScanCheck(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;
    MTD_CTX c;
    ULONG was;

    if (D == NULL || D->Mode == MTD_MODE_COPY || D->Paused || D->Bugcheck || D->WantFallback != 0)
        return;
    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    was = UnderrunLooks(D);
    (void)MwSynchronize(A, SyncCheck, &c);
    if ((UnderrunLooks(D) ^ was) > was)
        RecSums(A, D);
    if (c.Why == 0)
        c.Why = MtdIoCheck(A, D);
    if (c.Why != 0)
        WantFallback(A, D, c.Why);
}

/* ---- power ---- */

/* FRAME_DONE off for D3; IrqProbe remembers that it was on, to be
 * enabled and confirmed again in D0. */
static BOOLEAN SyncPause(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;
    BOOLEAN irq = D->DsiIrqOn;

    (void)SyncIrqOff(D);
    D->IrqProbe = irq;
    D->Paused = TRUE;
    return TRUE;
}

static BOOLEAN SyncResume(PVOID Context)
{
    MW_MTDISP *D = (MW_MTDISP *)Context;
    D->Paused = FALSE;
    return TRUE;
}

/* Leaving D0: the last picture into the framebuffer and OVL there, the
 * interrupt off, no register touched until D0 again. In D0 again: the
 * display asked back from the firmware and the loader, who drew the
 * progress of a hibernation (DxgkDdiSetPowerState); the layer must read the
 * framebuffer as it was found, every block clocked, or copying it is, and
 * still no register touched while one is not. The source is invisible, so
 * the picture black, until dxgkrnl has the first frame and says otherwise
 * ("PnP start operation", Plug and Play (PnP) in WDDM 1.2 and later); the
 * panel lights after this (adapter.c MwSetPowerState). */
static void Power(MW_ADAPTER *A, MW_MTDISP *D, BOOLEAN On)
{
    DXGK_DISPLAY_INFORMATION fb;
    NTSTATUS st;
    ULONG why = 0;
    BOOLEAN clocked;

    if (!On) {
        if (D->Paused)
            return;
        ExAcquireFastMutex(&A->CopyLock);       /* after a copy or a switch under way */
        if (D->Mode != MTD_MODE_COPY)
            ToFb(A, D, TRUE);
        (void)MwSynchronize(A, SyncPause, D);
        ExReleaseFastMutex(&A->CopyLock);
        MwMt6789Rec(A, MT_STEP_SCAN_POWER, STATUS_SUCCESS, 0, (ULONG)D->Mode, D->IrqProbe, D->Why);
        return;
    }
    if (!D->Paused)
        return;
    RtlZeroMemory(&fb, sizeof(fb));
    st = A->Dxgk.DxgkCbAcquirePostDisplayOwnership(A->Dxgk.DeviceHandle, &fb);
    MwLog(A, L"AcquirePostDisplayD0", (ULONG)st);
    clocked = AllClocked(D);
    if (!clocked || (NT_SUCCESS(st) && fb.Width != 0 &&
                     (fb.PhysicAddress.QuadPart != A->Fb.PhysicAddress.QuadPart || fb.Pitch != A->Fb.Pitch)))
        why = MTD_WHY_STATE;
    ExAcquireFastMutex(&A->CopyLock);
    A->SourceVisible = FALSE;
    if (A->FbVa != NULL)
        RtlZeroMemory(A->FbVa, A->FbSize);
    ExReleaseFastMutex(&A->CopyLock);
    if (why == 0 && D->Mode != MTD_MODE_COPY) {
        PUCHAR ovl = D->Ovl;
        ULONG keep = OVL_EN_ON | OVL_EN_BYPASS_SHADOW;
        if (MtdR(ovl, OVL_L_ADDR(D->Layer)) != A->Fb.PhysicAddress.LowPart ||
            (MtdR(ovl, OVL_EN) & keep) != (D->OvlEn & keep) || !(MtdR(ovl, OVL_SRC_CON) & (1u << D->Layer)))
            why = MTD_WHY_STATE;
        else
            why = MtdIoPower(A, D);
    }
    if (why != 0) {
        LONG from = D->Mode;
        D->Mode = MTD_MODE_COPY;
        D->Why = why;
        D->Fallbacks++;
        A->ScanOn = 0;
        MwMt6789Rec(A, MT_STEP_SCAN_FALLBACK, STATUS_UNSUCCESSFUL, why, (ULONG)from, D->F.Latches, D->F.Deferred);
    } else if (D->Mode != MTD_MODE_COPY) {
        /* The panel may run at another phase after D3: learned again. */
        MtsPhaseInit(&D->Ph, D->Active, D->Total, D->Ph.Nominal);
        D->LockRecorded = FALSE;
        D->Mode = MTD_MODE_BLANK;
    }
    if (clocked) {
        (void)MwSynchronize(A, SyncResume, D);
        if (D->Mode != MTD_MODE_COPY && D->IrqProbe && D->Blk[MTD_DSI] != NULL)
            (void)MwSynchronize(A, SyncIrqOn, D);
        else
            D->IrqProbe = FALSE;
        MtdColorResume(A, D);
    }
    MwMt6789Rec(A, MT_STEP_SCAN_POWER, why == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL, 1, (ULONG)D->Mode,
                D->IrqProbe, why);
}

/* SetPowerState for the adapter (adapter.c), PASSIVE_LEVEL: one step
 * against a late bind or a hand-back of the IOMMU's lease; in D0 again, a
 * bind that waited for it follows. */
void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    MW_MTDISP *D = A->Mt.Disp;

    if (D == NULL || D->Bugcheck)
        return;
    MtdIoHold(D);
    Power(A, D, On);
    MtdIoLet(A, D, On);
}

/* ---- the rest of the scanout.c API ---- */

/* MwScanToFb's callers want the framebuffer on the screen: a blt present
 * to the primary (the newest frame copied there first), visibility off (the
 * framebuffer was just cleared), the bugcheck screen (at once, no lock:
 * interrupts are off). */
void MwScanToFb(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;

    if (D == NULL || D->Mode == MTD_MODE_COPY)
        return;
    if (A->Hdmi.ToFbFrom == 7 || KeGetCurrentIrql() > DISPATCH_LEVEL) {
        D->Bugcheck = TRUE;
        if (D->Ovl != NULL && !D->Paused)
            MtdW(D->Ovl, OVL_L_ADDR(D->Layer), (ULONG)D->F.FbPa);
        MtsToFb(&D->F);
        return;
    }
    if (D->Paused || D->Bugcheck)
        return;
    ToFb(A, D, A->Hdmi.ToFbFrom != 1);
}

/* The flip path's own test (display.c): no flip is ever shown at once on
 * the MT6789, so it always reads as scan-out off; MwScanQueue takes the
 * flips of 2a and 2b. */
ULONG MwScanWhy(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

/* In 2a or 2b every flip with a primary is the scan mode's. */
BOOLEAN MwScanUsable(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    MW_MTDISP *D = A->Mt.Disp;
    return D != NULL && D->Mode != MTD_MODE_COPY && !D->Paused && !D->Bugcheck && P != NULL;
}

static BOOLEAN SyncRetake(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    c->D->TakenSeq = c->A->FlipSeq - 1;
    return TRUE;
}

/* Visible again (display.c): the newest flip goes on the screen again. */
BOOLEAN MwScanFlip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    MW_MTDISP *D = A->Mt.Disp;
    MTD_CTX c;

    if (!MwScanUsable(A, P))
        return FALSE;
    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    (void)MwSynchronize(A, SyncRetake, &c);
    Wake(A, D);
    return TRUE;
}

/* DxgkDdiGetScanLine (command.c): whether OVL is between frames, else the
 * row it is at (0 in the blank, as D3DRASTER_STATUS has it). FALSE while
 * its registers are not to be read. */
BOOLEAN MwScanLine(MW_ADAPTER *A, BOOLEAN *InBlank, UINT *Line)
{
    MW_MTDISP *D = A->Mt.Disp;
    PUCHAR ovl = D != NULL && !D->Paused ? OvlAny(D) : NULL;
    ULONG row;

    if (ovl == NULL)
        return FALSE;
    *InBlank = FsmWaiting(MtdR(ovl, OVL_FLOW_CTRL_DBG));
    row = OVL_ROW(MtdR(ovl, OVL_ADDCON_DBG));
    *Line = *InBlank ? 0 : min(row, A->Fb.Height - 1);
    return TRUE;
}

ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Which);
    *FaultAddr = 0;
    return 0xFFFFFFFFu;
}

/* HdmiExtend's second source (scanout.c on the RK3576): the MT6789 has no
 * HDMI, so there is never a second source to show. */
ULONG MwScan2Why(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

BOOLEAN MwScan2Flip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

void MwScan2ToFb(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

/* The same for any extra source (scanout.c: HdmiExtend's and the RK3588
 * UsbcDp's): none on the MT6789. */
ULONG MwScanXWhy(MW_ADAPTER *A, const MW_SRC2 *S, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(S);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

BOOLEAN MwScanXFlip(MW_ADAPTER *A, MW_SRC2 *S, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(S);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

void MwScanXToFb(MW_ADAPTER *A, MW_SRC2 *S)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(S);
}

/* For the RK3588's readback trace (hdmi.c MwR88Readback): no VOP2 IOMMU
 * here. */
ULONG MwScanDiag(MW_ADAPTER *A, ULONG Iova, ULONG *Dte0, ULONG *Dte1)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Iova);
    *Dte0 = *Dte1 = 0;
    return 0;
}

void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Mst);
    UNREFERENCED_PARAMETER(Cfg);
    UNREFERENCED_PARAMETER(Pa);
}

/* No scaler is set up on the MT6789: only the firmware's own size. */
BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How)
{
    UNREFERENCED_PARAMETER(How);
    return Width == A->Fb.Width && Height == A->Fb.Height;
}

void MwScanNativeWindow(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

/* MAP_APERTURE_SEGMENT (memory.c, MmuLock held): a primary OVL can read
 * in place gets its address: a slot's in the display IOMMU while OVL's
 * ports translate (any pages), otherwise the pages' own (one run below
 * 4 GB). An MW_ALLOC_SCANOUT allocation (a shared buffer DWM may flip to
 * by direct flip) is taken as a primary. */
void MwScanMap(MW_ADAPTER *A, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    MW_MTDISP *D = A->Mt.Disp;
    BOOLEAN cached;
    mts_u32 why;

    P->ScanIova = 0;
    if (D == NULL || D->Mode == MTD_MODE_COPY || !MtsFlippable(P->Flags))
        return;
    cached = (P->Flags & MW_ALLOC_CACHED) != 0;
    if (D->Io.Port == MTI_PORT_TRANSLATE) {
        why = MtsShapeWhy(Pages, P->Width, P->Height, P->Pitch, (mts_u32)P->Format, A->Fb.Width, A->Fb.Height,
                          A->Fb.Pitch, cached);
        if (why == MTS_DIRECT_OK && !MtdIoMap(A, D, P, Pfn, Pages))
            why = MTS_DIRECT_NO_SLOT;
    } else {
        why = MtsDirectWhy((const mts_u64 *)Pfn, Pages, P->Width, P->Height, P->Pitch, (mts_u32)P->Format,
                           A->Fb.Width, A->Fb.Height, A->Fb.Pitch, MTD_PA_LIMIT, cached);
        if (why == MTS_DIRECT_OK)
            P->ScanIova = (ULONG)((ULONG64)Pfn[0] << PAGE_SHIFT);
    }
    D->DirectWhy[why < MTS_DIRECT_REASONS ? why : 0]++;
    if (why == MTS_DIRECT_OK) {
        D->DirectMaps++;
        A->ScanMaps++;
    }
}

/* The primary's pending frame dropped, whether OVL shows it, and its slot
 * (if any) closed to new frames. */
static BOOLEAN SyncForget(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    MW_MTDISP *D = c->D;

    c->Shown = MtsForget(&D->F, (mts_u64)(ULONG_PTR)c->P) != 0;
    c->Idx = MtiFind(&D->Io, (mts_u64)(ULONG_PTR)c->P);
    MtiLeave(&D->Io, c->Idx);
    return TRUE;
}

/* UNMAP_APERTURE_SEGMENT or the allocation's end (memory.c, MmuLock held,
 * APC_LEVEL): a primary OVL reads in place loses its pages after this
 * returns, so OVL goes to the framebuffer first, with the same picture.
 * Through the IOMMU its slot's entries come out only once OVL cannot be
 * reading them any more. */
void MwScanUnmap(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    MW_MTDISP *D = A->Mt.Disp;
    MTD_CTX c;
    ULONG iova = P->ScanIova;

    P->ScanIova = 0;
    if (D == NULL || iova == 0)
        return;
    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    c.P = P;
    (void)MwSynchronize(A, SyncForget, &c);
    if (c.Shown) {
        PUCHAR src = A->FbVa != NULL ? ReadView(P) : NULL;
        if (src != NULL)
            RtlCopyMemory(A->FbVa, src, A->FbSize);
        (void)MtdWaitBlank(A, D, 40000);
        (void)MwSynchronize(A, SyncToFb, &c);
        if (c.Idx == MTI_NONE) {
            LARGE_INTEGER frame;
            frame.QuadPart = -200000;   /* 20 ms: OVL is done with the pages */
            KeDelayExecutionThread(KernelMode, FALSE, &frame);
        }
    }
    if (c.Idx != MTI_NONE && !MtdIoUnmap(A, D, c.Idx))
        WantFallback(A, D, MTD_WHY_IOMMU_STATE);
}

static BOOLEAN SyncShownState(PVOID Context)
{
    MTD_CTX *c = (MTD_CTX *)Context;
    c->Buf = c->D->F.Shown.Buf;
    c->Seq = (LONG)c->D->F.Latches;
    return TRUE;
}

/* MW_ESCAPE_SCANOUT on the MT6789 (docs/MT6789-DISPLAY.md): Mode 0 or 2
 * asks for copying from now on, 4 and 5 set ScanOut for the next start, 1
 * and 3 only report. Status: 1 in 2a or 2b, 4 a back buffer or primary on
 * the screen, 8 in 2b; ~0 without the display blocks. */
NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *Esc)
{
    MW_MTDISP *D = A->Mt.Disp;
    MTD_CTX c;

    if (Esc->Mode == 4 || Esc->Mode == 5) {
        MwSetSetting(A, L"ScanOut", Esc->Mode == 5 ? 1u : 0u);
        A->ScanSetting = Esc->Mode == 5;
        Esc->Mode = 3;
    }
    if (D == NULL) {
        Esc->Status = 0xFFFFFFFFu;
        return STATUS_SUCCESS;
    }
    if ((Esc->Mode == 0 || Esc->Mode == 2) && D->Mode != MTD_MODE_COPY)
        WantFallback(A, D, MTD_WHY_ESCAPE);
    RtlZeroMemory(&c, sizeof(c));
    c.A = A;
    c.D = D;
    (void)MwSynchronize(A, SyncShownState, &c);
    Esc->Status = (D->Mode != MTD_MODE_COPY ? 1u : 0) | (c.Buf != MTS_BUF_FB ? 4u : 0) |
                  (D->Mode == MTD_MODE_FRAMEDONE ? 8u : 0);
    Esc->Mmu0Status = D->Mode == MTD_MODE_FRAMEDONE ? FrameDoneMilliHz(D) : MtsMilliHz(&D->Ph);
    Esc->Mmu1Status = D->Why;
    Esc->Flips = (ULONG)c.Seq;
    Esc->Maps = D->DirectMaps;
    Esc->ToFbs = A->ScanToFbs;
    Esc->Mismatch = D->LateLatch;
    Esc->NoSlot = D->CopyNoBack;
    Esc->FbPa = A->Fb.PhysicAddress.LowPart;
    Esc->Faults = D->Fallbacks;
    Esc->FaultAddr = D->F.Deferred;
    return STATUS_SUCCESS;
}

#endif /* MALI_SOC_MT6789 */
