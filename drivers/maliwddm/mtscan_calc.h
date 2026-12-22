/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MT6789 scan-out, the arithmetic and the bookkeeping only
 * (scanout_mt6789.c does the register reads and writes and the locking;
 * docs/MT6789-DISPLAY.md explains the whole).
 *
 * Three things live here, so that tests/mtdisplay-host can run them:
 *
 * 1. The phase of the panel's frames, learned from OVL's line counter.
 *    Each sample is a time and the row OVL was producing. In the active
 *    rows OVL is held to the DSI link's pace through RDMA0, so a row and
 *    the line period place that frame's row 0 in time. Consecutive frames
 *    give the frame period; once it is known, every sample checks it and
 *    trims it. The firmware's timing says roughly 60 Hz, the panel may
 *    run a few hertz off that: the period is measured, never assumed.
 *
 * 2. The flip bookkeeping: which buffer OVL reads (Shown), which one it is
 *    to read from the next vertical blank on (Pending), and which back
 *    buffer the copy thread is writing (Filling). A buffer that OVL reads
 *    or is about to read is never written, the firmware's framebuffer is
 *    never a back buffer, and a vsync reports the flip whose pixels OVL
 *    actually reads.
 *
 * 3. The checks on a primary that OVL may read directly: physically
 *    contiguous pages, inside the address range OVL can reach, the
 *    framebuffer's size, pitch and pixel layout.
 *
 * Times are 100 ns units (interrupt time), signed so that differences
 * need no care. Plain C with no WDK header.
 */
#ifndef MW_MTSCAN_CALC_H
#define MW_MTSCAN_CALC_H

#include "rotate.h"

#ifdef _MSC_VER
#define MTS_INLINE static __inline
#else
#define MTS_INLINE static inline
#endif

typedef unsigned int mts_u32;
typedef int mts_s32;
typedef unsigned long long mts_u64;
typedef long long mts_s64;

/* ---- 1. the frame phase ---- */

/* Rows near either end of the picture are not used to place row 0: at the
 * start OVL fills RDMA0's buffer faster than the link drains it, at the end
 * it may already be done. */
#define MTS_EDGE_ROWS           16u
/* A sample agrees with the model when it lands within this many line
 * periods of where the model puts it. */
#define MTS_TOL_LINES           4
/* Samples that agree before the phase is called locked, and samples in a
 * row that disagree before it is learned again. */
#define MTS_LOCK_GOOD           8u
#define MTS_RESET_BAD           3u
/* Plausible frame periods: 20 to 240 Hz, as vsync_calc.h. */
#define MTS_FRAME_MIN           41667
#define MTS_FRAME_MAX           500000
/* The period is measured from a row 0 this many frames back at most, then
 * from the latest one again (about a minute: slow drift is followed). */
#define MTS_BASE_MAX            4096

typedef struct _MTS_PHASE {
    mts_u32 Active;             /* the picture's rows */
    mts_u32 Total;              /* a frame's lines, blanking included */
    mts_s64 Nominal;            /* a frame from the mode's timing, 100 ns */
    mts_s64 FrameQ8;            /* a frame as measured, 100 ns << 8 */
    mts_s64 Anchor;             /* the latest frame's row 0, extrapolated, 100 ns */
    mts_u32 Samples;            /* samples that placed a row 0 */
    mts_u32 Good, Bad;          /* agreeing / disagreeing samples in a row */
    mts_u32 Locked;
    mts_u32 Resets;             /* times the phase was learned again */
    mts_u32 Skipped;            /* samples outside the usable rows */
    mts_s64 LastResidual;       /* 100 ns */
    mts_s64 MaxResidual;        /* largest agreeing residual since the lock */
    mts_s64 Base;               /* the row 0 the period is measured from, 100 ns */
    mts_s64 BaseFrames;         /* frames from Base to Anchor, all of them agreeing */
    mts_s64 FrameFrames;        /* frames FrameQ8 was measured over (0: the mode's) */
} MTS_PHASE;

MTS_INLINE mts_s64 MtsAbs(mts_s64 V)
{
    return V < 0 ? -V : V;
}

/* Rounded division of a signed value by a positive one. */
MTS_INLINE mts_s64 MtsDivRound(mts_s64 N, mts_s64 D)
{
    return N >= 0 ? (N + D / 2) / D : -((-N + D / 2) / D);
}

MTS_INLINE void MtsPhaseInit(MTS_PHASE *P, mts_u32 Active, mts_u32 Total, mts_s64 Nominal)
{
    mts_u32 resets = P->Resets;
    unsigned char *b = (unsigned char *)P;
    for (unsigned i = 0; i < sizeof(*P); i++)
        b[i] = 0;
    if (Nominal < MTS_FRAME_MIN || Nominal > MTS_FRAME_MAX)
        Nominal = 166667;
    if (Total <= Active || Active == 0) {
        Active = Active != 0 ? Active : 1;
        Total = Active + 1;
    }
    P->Active = Active;
    P->Total = Total;
    P->Nominal = Nominal;
    P->FrameQ8 = Nominal << 8;
    P->Resets = resets;
}

/* One line period, 100 ns << 8. */
MTS_INLINE mts_s64 MtsLineQ8(const MTS_PHASE *P)
{
    return P->FrameQ8 / P->Total;
}

/* Where row Row of the frame whose row 0 is at Zero falls in time. */
MTS_INLINE mts_s64 MtsRowTime(const MTS_PHASE *P, mts_s64 Zero, mts_s64 Row)
{
    return Zero + ((Row * MtsLineQ8(P)) >> 8);
}

/* The period measured again from Zero, K frames after the anchor, which
 * agrees: over every frame since Base, so one sample's error (a line, the
 * row being whole) is divided by all of them. The period kept is the one
 * measured over the most frames, or over a whole MTS_BASE_MAX. */
MTS_INLINE void MtsPhaseTake(MTS_PHASE *P, mts_s64 Zero, mts_s64 K)
{
    P->BaseFrames += K;
    P->Anchor = Zero;
    if (P->BaseFrames >= P->FrameFrames || P->BaseFrames >= MTS_BASE_MAX) {
        P->FrameQ8 = MtsDivRound((Zero - P->Base) * 256, P->BaseFrames);
        P->FrameFrames = P->BaseFrames;
    }
    if (P->BaseFrames >= MTS_BASE_MAX) {
        /* Measured again from here; this period is kept until the new
         * measure is as long. */
        P->Base = Zero;
        P->BaseFrames = 0;
    }
}

/* A new measure of the period starts at Zero (the first sample, a gap, a
 * new phase); the period measured so far is kept until it is longer. */
MTS_INLINE void MtsPhaseRebase(MTS_PHASE *P, mts_s64 Zero)
{
    P->Anchor = Zero;
    P->Base = Zero;
    P->BaseFrames = 0;
}

/* A sample: at time T OVL was producing row Row. Returns 1 if it placed a
 * row 0 (agreeing or not), 0 if the row cannot be used. */
MTS_INLINE int MtsPhaseSample(MTS_PHASE *P, mts_s64 T, mts_u32 Row)
{
    mts_s64 zero, d, k, r, tol, frame;

    if (Row < MTS_EDGE_ROWS || Row + MTS_EDGE_ROWS > P->Active) {
        P->Skipped++;
        return 0;
    }
    zero = T - (((mts_s64)Row * MtsLineQ8(P)) >> 8);
    if (P->Samples == 0) {
        MtsPhaseRebase(P, zero);
        P->Samples = 1;
        return 1;
    }
    P->Samples++;
    frame = P->FrameQ8 >> 8;
    d = zero - P->Anchor;
    k = MtsDivRound(d * 256, P->FrameQ8);
    tol = (MTS_TOL_LINES * MtsLineQ8(P)) >> 8;
    if (k <= 0) {
        /* The same frame again (two samples in one frame), or an older one. */
        r = d - ((k * P->FrameQ8) >> 8);
        if (k == 0 && MtsAbs(r) <= tol)
            return 1;
        P->Bad++;
        P->Good = 0;
        goto check_reset;
    }
    r = d - ((k * P->FrameQ8) >> 8);
    if (k > 240 && !(P->Locked && MtsAbs(r) <= tol && k * 4 < P->FrameFrames * P->Total)) {
        /* A long gap (the vsync was off), and row 0 is not where the period
         * puts it, or the gap's frames cannot be counted: the period's own
         * error, a line at each end of the frames it was measured over, may
         * add up to half a frame. Start again from here, keeping the period
         * if it was learned (only the agreement is counted again). */
        MtsPhaseRebase(P, zero);
        P->Good = P->Locked || P->Good >= 2 ? 2 : 0;
        if (P->Good == 0)
            P->FrameFrames = 0;     /* not learned: the next measure replaces it */
        P->Bad = 0;
        P->Locked = 0;
        return 1;
    }
    P->LastResidual = r;
    if (!P->Locked && P->Good < 2) {
        /* Learning the period: frames apart by k, the period is d / k,
         * if that is plausible and within a fifth of what the mode says;
         * from the first sample on, it is measured over all of them. */
        mts_s64 f = MtsDivRound(d, k);
        if (f >= MTS_FRAME_MIN && f <= MTS_FRAME_MAX && MtsAbs(f - P->Nominal) * 5 <= P->Nominal &&
            (P->Good == 0 || MtsAbs(f - frame) <= tol)) {
            MtsPhaseTake(P, zero, k);
            P->Good++;
            P->Bad = 0;
            return 1;
        }
        P->Bad++;
        P->Good = 0;
        P->FrameFrames = 0;
        MtsPhaseRebase(P, zero);
        goto check_reset;
    }
    if (MtsAbs(r) <= tol) {
        /* Agrees: the period measured again over every agreeing frame,
         * the anchor moved to this frame. */
        MtsPhaseTake(P, zero, k);
        P->Good++;
        P->Bad = 0;
        if (P->Good >= MTS_LOCK_GOOD && !P->Locked) {
            P->Locked = 1;
            P->MaxResidual = 0;
        }
        if (P->Locked && MtsAbs(r) > P->MaxResidual)
            P->MaxResidual = MtsAbs(r);
        return 1;
    }
    P->Bad++;
    P->Good = 0;
check_reset:
    if (P->Bad >= MTS_RESET_BAD) {
        MtsPhaseRebase(P, zero);
        P->FrameFrames = 0;
        P->FrameQ8 = P->Nominal << 8;
        P->Samples = 1;
        P->Good = 0;
        P->Bad = 0;
        P->Locked = 0;
        P->Resets++;
    }
    return 1;
}

/* The row 0 of the frame that T falls in (its row 0 is at or before T). */
MTS_INLINE mts_s64 MtsFrameZero(const MTS_PHASE *P, mts_s64 T)
{
    mts_s64 d = T - P->Anchor, k;
    k = (d * 256) / P->FrameQ8;
    if (d < 0 && (k * P->FrameQ8) >> 8 != d)
        k--;                    /* floor */
    return P->Anchor + ((k * P->FrameQ8) >> 8);
}

/*
 * The vertical blank as OVL sees it, for the frame whose row 0 is at Zero:
 * from DoneRows past the last row (OVL has read the whole picture) to
 * LeadRows before the next frame's row 0 (OVL may start fetching the next
 * frame that early: the next frame's start of frame comes at the start of
 * the vertical sync, and RDMA0's buffer is filled ahead of the link).
 */
typedef struct _MTS_WINDOW {
    mts_s64 Open;               /* the first moment a layer address may be written */
    mts_s64 Close;              /* the last */
} MTS_WINDOW;

MTS_INLINE MTS_WINDOW MtsBlank(const MTS_PHASE *P, mts_s64 Zero, mts_u32 DoneRows, mts_u32 LeadRows)
{
    MTS_WINDOW w;
    w.Open = MtsRowTime(P, Zero, (mts_s64)P->Active + DoneRows);
    w.Close = MtsRowTime(P, Zero, (mts_s64)P->Total - LeadRows);
    return w;
}

/* Whether T lies inside its frame's blank. Only meaningful when locked. */
MTS_INLINE int MtsInBlank(const MTS_PHASE *P, mts_s64 T, mts_u32 DoneRows, mts_u32 LeadRows)
{
    MTS_WINDOW w = MtsBlank(P, MtsFrameZero(P, T), DoneRows, LeadRows);
    return T >= w.Open && T <= w.Close;
}

/* When the next tick should fire, after Now: at row Row (past Active for a
 * point in the blank) of the first frame whose point is still at least Lead
 * after Now (time for the timer to be set). */
MTS_INLINE mts_s64 MtsAim(const MTS_PHASE *P, mts_s64 Now, mts_s64 Row, mts_s64 Lead)
{
    mts_s64 zero = MtsFrameZero(P, Now), t;
    for (int i = 0; i < 4; i++) {
        t = MtsRowTime(P, zero, Row);
        if (t >= Now + Lead)
            return t;
        zero += P->FrameQ8 >> 8;
    }
    return Now + (P->FrameQ8 >> 8);
}

/* The measured rate in millihertz, 0 before there is one. */
MTS_INLINE mts_u32 MtsMilliHz(const MTS_PHASE *P)
{
    if (P->FrameQ8 <= 0)
        return 0;
    return (mts_u32)(((mts_u64)10000000ull * 1000ull * 256ull + (mts_u64)P->FrameQ8 / 2) / (mts_u64)P->FrameQ8);
}

/* ---- 2. the flips ---- */

#define MTS_BUF_NONE            0u
#define MTS_BUF_FB              1u      /* the firmware's framebuffer */
#define MTS_BUF_DIRECT          2u      /* a primary OVL reads in place */
#define MTS_BUF_BACK            8u      /* back buffer i is MTS_BUF_BACK + i */
#define MTS_BACK_MAX            4u
#define MTS_NO_BACK             0xFFu

typedef struct _MTS_FRAME {
    mts_u32 Buf;                /* MTS_BUF_* */
    mts_s32 Seq;                /* the flip's sequence number */
    mts_u64 Pa;                 /* what OVL reads */
    mts_u64 FlipAddr;           /* the flip's PrimaryAddress, which the vsync reports */
    mts_u64 Owner;              /* the primary (direct), 0 otherwise */
    mts_u64 Tick;               /* when the flip was made, for the statistics */
} MTS_FRAME;

typedef struct _MTS_FLIPS {
    MTS_FRAME Shown;
    MTS_FRAME Pending;          /* Buf == MTS_BUF_NONE: nothing waits */
    mts_u32 Filling;            /* a back buffer's index, MTS_NO_BACK if none */
    mts_u32 Backs;
    mts_u64 BackPa[MTS_BACK_MAX];
    mts_u64 FbPa;
    mts_u32 Latches;            /* layer address writes */
    mts_u32 Same;               /* latches that needed no write: the same buffer again */
    mts_u32 Deferred;           /* a latch put off: not in the blank */
    mts_u32 Replaced;           /* a pending frame replaced by a newer one before its blank */
    mts_u32 NoBack;             /* no back buffer free to copy into */
} MTS_FLIPS;

/* Seq: the newest flip so far, which the framebuffer is taken to show. */
MTS_INLINE void MtsFlipsInit(MTS_FLIPS *F, mts_u64 FbPa, const mts_u64 *BackPa, mts_u32 Backs, mts_s32 Seq)
{
    unsigned char *b = (unsigned char *)F;
    for (unsigned i = 0; i < sizeof(*F); i++)
        b[i] = 0;
    if (Backs > MTS_BACK_MAX)
        Backs = MTS_BACK_MAX;
    F->FbPa = FbPa;
    F->Backs = Backs;
    for (mts_u32 i = 0; i < Backs; i++)
        F->BackPa[i] = BackPa[i];
    F->Shown.Buf = MTS_BUF_FB;
    F->Shown.Pa = FbPa;
    F->Shown.Seq = Seq;
    F->Pending.Buf = MTS_BUF_NONE;
    F->Filling = MTS_NO_BACK;
}

MTS_INLINE int MtsIsBack(mts_u32 Buf, mts_u32 I)
{
    return Buf == MTS_BUF_BACK + I;
}

/* A back buffer to copy the next frame into: not the one OVL reads, not
 * the one it is to read next, none while one is being written. MTS_NO_BACK
 * if there is none (the copy waits for a blank). */
MTS_INLINE mts_u32 MtsFreeBack(const MTS_FLIPS *F)
{
    for (mts_u32 i = 0; i < F->Backs && F->Filling == MTS_NO_BACK; i++)
        if (!MtsIsBack(F->Shown.Buf, i) && !MtsIsBack(F->Pending.Buf, i))
            return i;
    return MTS_NO_BACK;
}

/* The same, and marked as being written. */
MTS_INLINE mts_u32 MtsPickBack(MTS_FLIPS *F)
{
    mts_u32 i = MtsFreeBack(F);

    if (i == MTS_NO_BACK)
        F->NoBack++;
    else
        F->Filling = i;
    return i;
}

/* Whether flip sequence A is older than B (sequence numbers wrap). */
MTS_INLINE int MtsOlder(mts_s32 A, mts_s32 B)
{
    return (mts_s32)((mts_u32)A - (mts_u32)B) < 0;
}

/* The copy into back buffer I is done: it is the frame to show next. A
 * frame that was waiting is dropped (its buffer is free again). A copy of
 * a flip older than the one waiting or shown (a newer flip was queued in
 * place meanwhile, or its picture copied into the framebuffer) is dropped
 * instead: returns 0, and the buffer is free. */
MTS_INLINE int MtsFilled(MTS_FLIPS *F, mts_u32 I, mts_u64 FlipAddr, mts_s32 Seq, mts_u64 Tick)
{
    if (I >= F->Backs || F->Filling != I)
        return 0;
    if ((F->Pending.Buf != MTS_BUF_NONE && MtsOlder(Seq, F->Pending.Seq)) || MtsOlder(Seq, F->Shown.Seq)) {
        F->Filling = MTS_NO_BACK;
        return 0;
    }
    if (F->Pending.Buf != MTS_BUF_NONE)
        F->Replaced++;
    F->Pending.Buf = MTS_BUF_BACK + I;
    F->Pending.Seq = Seq;
    F->Pending.Pa = F->BackPa[I];
    F->Pending.FlipAddr = FlipAddr;
    F->Pending.Owner = 0;
    F->Pending.Tick = Tick;
    F->Filling = MTS_NO_BACK;
    return 1;
}

/* The copy into back buffer I was given up. */
MTS_INLINE void MtsFillAbandon(MTS_FLIPS *F, mts_u32 I)
{
    if (F->Filling == I)
        F->Filling = MTS_NO_BACK;
}

/* A primary OVL can read in place is the frame to show next. */
MTS_INLINE void MtsQueueDirect(MTS_FLIPS *F, mts_u64 Pa, mts_u64 FlipAddr, mts_s32 Seq, mts_u64 Owner,
                               mts_u64 Tick)
{
    if (F->Pending.Buf != MTS_BUF_NONE)
        F->Replaced++;
    F->Pending.Buf = MTS_BUF_DIRECT;
    F->Pending.Seq = Seq;
    F->Pending.Pa = Pa;
    F->Pending.FlipAddr = FlipAddr;
    F->Pending.Owner = Owner;
    F->Pending.Tick = Tick;
}

#define MTS_LATCH_NOTHING       0       /* nothing waits */
#define MTS_LATCH_DEFER         1       /* not in the blank: the next one */
#define MTS_LATCH_SAME          2       /* the buffer OVL already reads: no write */
#define MTS_LATCH_WRITE         3       /* write *Pa to the layer address now */

/* At a vsync. InBlank: the caller has seen OVL between frames, with time
 * left before the next one. On MTS_LATCH_WRITE the caller writes *Pa while
 * still inside the same blank, under the same lock. */
MTS_INLINE int MtsLatch(MTS_FLIPS *F, int InBlank, mts_u64 *Pa)
{
    if (F->Pending.Buf == MTS_BUF_NONE)
        return MTS_LATCH_NOTHING;
    if (F->Pending.Pa == F->Shown.Pa) {
        F->Shown = F->Pending;
        F->Pending.Buf = MTS_BUF_NONE;
        F->Same++;
        return MTS_LATCH_SAME;
    }
    if (!InBlank) {
        F->Deferred++;
        return MTS_LATCH_DEFER;
    }
    *Pa = F->Pending.Pa;
    F->Shown = F->Pending;
    F->Pending.Buf = MTS_BUF_NONE;
    F->Latches++;
    return MTS_LATCH_WRITE;
}

/* The newest frame: the one waiting for the blank, else the one shown. */
MTS_INLINE const MTS_FRAME *MtsNewest(const MTS_FLIPS *F)
{
    return F->Pending.Buf != MTS_BUF_NONE ? &F->Pending : &F->Shown;
}

/* A primary is losing its pages. Its pending frame is dropped; returns 1
 * if OVL reads it now, and the caller must move OVL elsewhere before the
 * pages go. */
MTS_INLINE int MtsForget(MTS_FLIPS *F, mts_u64 Owner)
{
    if (Owner == 0)
        return 0;
    if (F->Pending.Buf == MTS_BUF_DIRECT && F->Pending.Owner == Owner)
        F->Pending.Buf = MTS_BUF_NONE;
    return F->Shown.Buf == MTS_BUF_DIRECT && F->Shown.Owner == Owner;
}

/* OVL reads the framebuffer in place of the primary it read, which lost
 * its pages (MtsForget returned 1) and whose picture the caller has put in
 * the framebuffer (its Seq is kept). A frame waiting is another primary's
 * or a back buffer's, newer than that picture: it stays, to be shown at
 * the next blank. */
MTS_INLINE void MtsShownGone(MTS_FLIPS *F)
{
    F->Shown.Buf = MTS_BUF_FB;
    F->Shown.Pa = F->FbPa;
    F->Shown.Owner = 0;
}

/* OVL reads the framebuffer again (a blt to the primary, fallback, stop,
 * bugcheck, a change of the ports), which the caller has given the newest
 * frame's picture (MtsNewest; the Seq of the one shown is kept). A frame
 * waiting is dropped. */
MTS_INLINE void MtsToFb(MTS_FLIPS *F)
{
    F->Pending.Buf = MTS_BUF_NONE;
    MtsShownGone(F);
}

/* ---- the copy into a back buffer ---- */

/* One row; the driver defines it as RtlCopyMemory. */
#ifndef MTS_COPY_ROW
#define MTS_COPY_ROW(Dst, Src, Bytes)                                          \
    do {                                                                       \
        unsigned char *d_ = (unsigned char *)(Dst);                            \
        const unsigned char *s_ = (const unsigned char *)(Src);                \
        for (unsigned long n_ = 0; n_ < (unsigned long)(Bytes); n_++)          \
            d_[n_] = s_[n_];                                                   \
    } while (0)
#endif

/* A primary of SrcW x SrcH (SrcPitch bytes a row) into a back buffer of the
 * panel's Sw x Sh (DstPitch), turned by Deg (rotate.h's angles). At 0 the
 * top left SrcW x SrcH, as the copy into the framebuffer does; at 90 and
 * 270 only a primary of the turned size, at 180 only one of the panel's.
 * Returns 0, touching nothing, for any other shape. */
MTS_INLINE int MtsFrameCopy(unsigned Deg, unsigned char *Dst, long DstPitch, unsigned Sw, unsigned Sh,
                            const unsigned char *Src, long SrcPitch, unsigned SrcW, unsigned SrcH)
{
    MW_ROT_RECT l;

    if (Deg == 0) {
        unsigned w = SrcW < Sw ? SrcW : Sw, h = SrcH < Sh ? SrcH : Sh;
        if (SrcPitch < (long)SrcW * 4)
            return 0;
        for (unsigned y = 0; y < h; y++)
            MTS_COPY_ROW(Dst + (long)y * DstPitch, Src + (long)y * SrcPitch, (unsigned long)w * 4);
        return 1;
    }
    if (Deg == 90 || Deg == 270) {
        if (SrcW != Sh || SrcH != Sw)
            return 0;
    } else if (Deg == 180) {
        if (SrcW != Sw || SrcH != Sh)
            return 0;
    } else {
        return 0;
    }
    if (SrcPitch < (long)SrcW * 4)
        return 0;
    l.Left = 0;
    l.Top = 0;
    l.Right = (long)SrcW;
    l.Bottom = (long)SrcH;
    MwRotCopy(Deg, Dst, DstPitch, Sw, Sh, Src, SrcPitch, 0, 0, &l);
    return 1;
}

/* ---- 3. a primary OVL may read in place ---- */

#define MTS_DIRECT_OK           0u
#define MTS_DIRECT_PAGES        1u      /* not one physically contiguous run */
#define MTS_DIRECT_RANGE        2u      /* past what OVL can address */
#define MTS_DIRECT_SHAPE        3u      /* size, pitch or format not the framebuffer's */
#define MTS_DIRECT_SHORT        4u      /* fewer pages than its rows need */
#define MTS_DIRECT_CACHED       5u      /* written through the CPU's caches, which OVL does not see */
#define MTS_DIRECT_NO_SLOT      6u      /* through the IOMMU: no slot free, or its entries failed */
#define MTS_DIRECT_REASONS      7u

/* Whether an allocation of these MW_ALLOC_* flags is one a flip may name,
 * and so worth an address OVL can read when it is mapped: a primary, or a
 * buffer the UMD marked as one DWM may flip to directly. */
#define MTS_ALLOC_PRIMARY       0x2u    /* MW_ALLOC_PRIMARY */
#define MTS_ALLOC_CPU           0x8u    /* MW_ALLOC_CPU */
#define MTS_ALLOC_SCANOUT       0x10u   /* MW_ALLOC_SCANOUT */

MTS_INLINE int MtsFlippable(mts_u32 Flags)
{
    return (Flags & (MTS_ALLOC_PRIMARY | MTS_ALLOC_SCANOUT)) != 0;
}

/* The bytes of such an allocation's kernel view, which is cached, that
 * leave the CPU's caches before a copy reads them: all of it, as far as its
 * Pages (0: not known) reach. The GPU is not coherent with those caches
 * (_CCA 0), so they may still hold what was there before it drew. None if
 * only the CPU writes it. */
MTS_INLINE mts_u64 MtsStaleBytes(mts_u32 Flags, mts_u64 Size, mts_u32 Pages)
{
    mts_u64 held = (mts_u64)Pages << 12;

    if (Flags & MTS_ALLOC_CPU)
        return 0;
    return Pages != 0 && Size > held ? held : Size;
}

/* Pfn[0..Pages): one run? */
MTS_INLINE int MtsContiguous(const mts_u64 *Pfn, mts_u32 Pages)
{
    for (mts_u32 i = 1; i < Pages; i++)
        if (Pfn[i] != Pfn[0] + i)
            return 0;
    return Pages != 0;
}

/* Whether a primary of W x H, Pitch, Format (D3DDDIFORMAT value) with
 * Pages pages is the framebuffer's picture as OVL's layer reads it, with
 * the framebuffer FbW x FbH, FbPitch: what OVL needs of a primary however
 * its pages are reached. Cached: the CPU writes it through its caches (OVL
 * is not coherent with them, and nothing cleans them at a flip). */
MTS_INLINE mts_u32 MtsShapeWhy(mts_u32 Pages, mts_u32 W, mts_u32 H, mts_u32 Pitch, mts_u32 Format,
                               mts_u32 FbW, mts_u32 FbH, mts_u32 FbPitch, int Cached)
{
    if (Cached)
        return MTS_DIRECT_CACHED;
    if (Pitch == 0)
        Pitch = W * 4;
    /* A8R8G8B8 (21) or X8R8G8B8 (22): the framebuffer's byte order. */
    if (W != FbW || H != FbH || Pitch != FbPitch || (Format != 21u && Format != 22u))
        return MTS_DIRECT_SHAPE;
    if ((mts_u64)Pages < (((mts_u64)Pitch * H + 4095u) >> 12))
        return MTS_DIRECT_SHORT;
    return MTS_DIRECT_OK;
}

/* Whether OVL may read such a primary in place at its physical pages
 * Pfn[0..Pages), with Limit the first physical address OVL cannot reach:
 * the shape, then one run below the limit. */
MTS_INLINE mts_u32 MtsDirectWhy(const mts_u64 *Pfn, mts_u32 Pages, mts_u32 W, mts_u32 H, mts_u32 Pitch,
                                mts_u32 Format, mts_u32 FbW, mts_u32 FbH, mts_u32 FbPitch, mts_u64 Limit,
                                int Cached)
{
    mts_u64 need, pa;
    mts_u32 why = MtsShapeWhy(Pages, W, H, Pitch, Format, FbW, FbH, FbPitch, Cached);

    if (why != MTS_DIRECT_OK)
        return why;
    if (Pitch == 0)
        Pitch = W * 4;
    need = ((mts_u64)Pitch * H + 4095u) >> 12;
    if (!MtsContiguous(Pfn, (mts_u32)need))
        return MTS_DIRECT_PAGES;
    pa = Pfn[0] << 12;
    if (pa + ((mts_u64)Pitch * H) > Limit)
        return MTS_DIRECT_RANGE;
    return MTS_DIRECT_OK;
}

/* ---- 4. a flip the scan-out shows at all ----
 * With SupportDirectFlip a flip may name an application's primary as well
 * as DWM's own (docs/MT6789-DISPLAY.md, "Direct and independent flip"),
 * and the driver must not flip to one it cannot show. One that has the
 * framebuffer's shape is read in place (section 3); any other is copied
 * into a back buffer, which takes 32-bit pixels in the framebuffer's byte
 * order: A8R8G8B8 (21) or X8R8G8B8 (22), or no format given (0), as every
 * primary had before formats were checked. The copy clips or turns a
 * primary of another size. Anything else is not shown: the flip is done
 * with the picture as it stands. W, H and Pitch as the copy takes them
 * (0 already replaced by the framebuffer's). */

#define MTS_FLIP_OK             0u
#define MTS_FLIP_FORMAT         1u      /* not 32-bit pixels in the framebuffer's byte order */
#define MTS_FLIP_EMPTY          2u      /* no rows or no columns */
#define MTS_FLIP_PITCH          3u      /* rows shorter than the width */
#define MTS_FLIP_SHORT          4u      /* its rows run past the allocation */
#define MTS_FLIP_REASONS        5u

MTS_INLINE int MtsFlipFormat(mts_u32 Format)
{
    return Format == 0u || Format == 21u || Format == 22u;
}

MTS_INLINE mts_u32 MtsFlipWhy(mts_u32 Format, mts_u32 W, mts_u32 H, mts_u32 Pitch, mts_u64 Bytes)
{
    if (!MtsFlipFormat(Format))
        return MTS_FLIP_FORMAT;
    if (W == 0 || H == 0)
        return MTS_FLIP_EMPTY;
    if ((mts_u64)Pitch < (mts_u64)W * 4u)
        return MTS_FLIP_PITCH;
    if ((mts_u64)Pitch * H > Bytes)
        return MTS_FLIP_SHORT;
    return MTS_FLIP_OK;
}

#endif
