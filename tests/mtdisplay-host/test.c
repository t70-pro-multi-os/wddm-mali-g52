// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/mtscan_calc.h and mtcolor_calc.h, the arithmetic and
 * bookkeeping of MT6789 scan-out modes 2a and 2b and of the gamma ramp
 * (docs/MT6789-DISPLAY.md), against a simulated panel and references
 * written out here:
 *
 * - the frame phase, learned from OVL line-counter samples taken at the
 *   driver's own tick times, with timer lateness, read jitter, long gaps
 *   and a phase jump, and the blank it predicts against the true one;
 * - the flips: fixed scenarios, then a long random run checking after
 *   every event that no buffer OVL reads or is about to read is written,
 *   that the framebuffer is never a back buffer, that an address is only
 *   written in a blank, and that the picture never goes back to an older
 *   flip;
 * - the copy into a back buffer at 0, 90, 180 and 270 degrees, against a
 *   per-pixel reference with the Basic Display Driver sample's angles;
 * - which primaries OVL may read in place;
 * - the display IOMMU's slots (mtiova_calc.h): the window, fixed
 *   scenarios, then random runs of maps, flips, copies, vsyncs, unmaps,
 *   faults and port switches against a model of the IOMMU's entries and
 *   of what OVL may still be reading, checking after every event that OVL
 *   is never pointed at, and never still reading, an address with no
 *   entry behind it, that a slot is never handed out with entries still
 *   in, and that the ports switch only while OVL reads the framebuffer;
 *   the same run without the hold after a slot leaves the screen must
 *   fail, so the check has teeth;
 * - the lease's discovery (MtiBind) against a fake owner failing each
 *   step, and every window the owner hands out against the slots;
 * - which flips the scan-out shows at all (MtsFlipWhy), and DWM's and an
 *   application's primaries of the framebuffer's shape each in a slot,
 *   flipped in place in turn, the application's swap chain made again;
 * - the lease's state (MTI_LIFE) as the owner arrives before or after the
 *   start, in D3, goes while the display scans, cancels its removal or
 *   disappears, again and again, and in random orders: nothing held once
 *   a query-remove returns, never two binds queued, every bind given back
 *   once;
 * - the late bind and the hand-back step by step among maps, unmaps,
 *   flips, copies, vsyncs, D3 and D0, with the IOMMU model's checks plus:
 *   no primary read in place while the gate is shut, no address left from
 *   the other side of a change, the newest flip shown at the end; the
 *   same runs leaving the slot addresses at the hand-back, or changing
 *   with a frame waiting, must fail;
 * - the ramp's classification and CCORR's and DITHER's register values.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/maliwddm/mtscan_calc.h"
#include "../../drivers/maliwddm/mtiova_calc.h"
#include "../../drivers/maliwddm/mtcolor_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

static unsigned long long rng = 0x9E3779B97F4A7C15ull;

static unsigned Rand(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (unsigned)(rng >> 16);
}

/* -J .. +J */
static long long Jitter(long long J)
{
    return J == 0 ? 0 : (long long)(Rand() % (unsigned)(2 * J + 1)) - J;
}

/* ---- a panel ---- */

/* The T70's: 2240 x 1400 at the firmware's timing, 1670 lines a frame. */
#define ACTIVE  1400u
#define TOTAL   1670u
#define LEAD    56u     /* VSA + VBP (40) + 16, as StartPhase */

typedef struct {
    double Zero0;       /* a frame's row 0, 100 ns */
    double Frame;       /* 100 ns */
} PANEL;

/* The row OVL produces at T, as the line counter reads it; Total or more
 * never (the blank reads as the last row, and FSM waiting). */
static unsigned PanelRow(const PANEL *P, double T)
{
    double ph = fmod(T - P->Zero0, P->Frame);
    if (ph < 0)
        ph += P->Frame;
    return (unsigned)(ph / (P->Frame / TOTAL));
}

/* The driver's tick loop (MwScanAim, MwScanSample, Tick2a) over Ticks ticks
 * from *T: the first tick found locked, the first found learning and the
 * first locked again after that (-1: none); counts ticks aimed into the
 * blank that landed outside the window OVL is safe in. */
typedef struct {
    int LockedAt, UnlockedAt, RelockedAt;
    unsigned Aimed, Missed, Samples;
} RUN;

static RUN Drive(MTS_PHASE *Ph, const PANEL *P, double *T, unsigned Ticks, long long Late, long long ReadJitter)
{
    RUN r = { -1, -1, -1, 0, 0, 0 };
    unsigned aimed = 0;
    int sampleNext = 0, wasAim = 0;

    for (unsigned i = 0; i < Ticks; i++) {
        double t = *T;
        unsigned row = PanelRow(P, t);

        if (wasAim) {
            r.Aimed++;
            /* The tick is in the window OVL is safe in: past the picture, at
             * least LEAD rows before the next frame. */
            if (row < ACTIVE || row > TOTAL - LEAD)
                r.Missed++;
        }
        if (row < ACTIVE) {
            if (MtsPhaseSample(Ph, (mts_s64)(t + Jitter(ReadJitter)), row))
                r.Samples++;
        }
        if (Ph->Locked && r.LockedAt < 0)
            r.LockedAt = (int)i;
        if (!Ph->Locked && r.UnlockedAt < 0)
            r.UnlockedAt = (int)i;
        if (Ph->Locked && r.UnlockedAt >= 0 && r.RelockedAt < 0)
            r.RelockedAt = (int)i;
        /* The next tick. */
        if (!Ph->Locked) {
            mts_s64 period = Ph->Nominal;
            *T = t + (double)(period + period / 8);
            wasAim = 0;
        } else {
            mts_s64 now = (mts_s64)t, aim;
            /* Every eighth an extra tick at the middle of the picture,
             * only to sample; the others into the blank. */
            sampleNext = (++aimed % 8) == 0;
            aim = MtsAim(Ph, now, sampleNext ? (mts_s64)ACTIVE / 2 : (mts_s64)ACTIVE + 12, 6000);
            CHECK(aim >= now + 6000, "tick aimed %lld before the lead", (long long)(aim - now));
            *T = (double)aim + (double)(Rand() % (unsigned)(Late + 1));
            wasAim = !sampleNext;
        }
    }
    return r;
}

/* How far the learned row 0 is from the panel's, at T, in lines. */
static double PhaseOff(const MTS_PHASE *Ph, const PANEL *P, double T)
{
    double d = fmod((double)MtsFrameZero(Ph, (mts_s64)T) - P->Zero0, P->Frame);
    if (d > P->Frame / 2)
        d -= P->Frame;
    if (d < -P->Frame / 2)
        d += P->Frame;
    return d / (P->Frame / TOTAL);
}

static void TestPhase(double Hz, mts_s64 Nominal, const char *What)
{
    MTS_PHASE ph;
    PANEL p = { 12345.0, 1e7 / Hz };
    double t = 777.0;
    RUN r;
    unsigned mhz, want = (unsigned)(Hz * 1000 + 0.5);

    memset(&ph, 0, sizeof(ph));
    MtsPhaseInit(&ph, ACTIVE, TOTAL, Nominal);
    /* Timer up to 300 us late, register reads 2 us apart. */
    r = Drive(&ph, &p, &t, 600, 3000, 20);
    mhz = MtsMilliHz(&ph);
    CHECK(r.LockedAt >= 0 && r.LockedAt < 60, "%s: locked at tick %d", What, r.LockedAt);
    CHECK(mhz + 3 >= want && mhz <= want + 3, "%s: %u mHz, panel %u", What, mhz, want);
    CHECK(r.Missed == 0, "%s: %u of %u ticks aimed into the blank landed outside it", What, r.Missed, r.Aimed);
    CHECK(r.Aimed > 400, "%s: only %u ticks aimed", What, r.Aimed);
    CHECK(ph.MaxResidual <= (mts_s64)(4 * p.Frame / TOTAL), "%s: residual %lld", What, (long long)ph.MaxResidual);
    CHECK(fabs(ph.FrameQ8 / 256.0 - p.Frame) < 4, "%s: frame %.2f, panel %.2f", What, ph.FrameQ8 / 256.0, p.Frame);
    CHECK(fabs(PhaseOff(&ph, &p, t)) <= 2, "%s: row 0 %.1f lines off", What, PhaseOff(&ph, &p, t));

    /* The predicted blank against the true one, for the next half second
     * without a sample. */
    {
        unsigned bad = 0;
        double t0 = t;
        for (unsigned f = 0; f < 30; f++) {
            double at = t0 + f * p.Frame + (Rand() % 1000) * p.Frame / 1000;
            MTS_WINDOW w = MtsBlank(&ph, MtsFrameZero(&ph, (mts_s64)at), 0, LEAD);
            unsigned ro = PanelRow(&p, (double)w.Open + 30), rc = PanelRow(&p, (double)w.Close - 30);
            /* The window's ends, a few microseconds in, are in the true
             * blank (rows Active .. Total - 1). */
            if (ro < ACTIVE - 2 || rc < ACTIVE || rc > TOTAL - LEAD + 4)
                bad++;
            if (!MtsInBlank(&ph, (mts_s64)((w.Open + w.Close) / 2), 0, LEAD))
                bad++;
        }
        CHECK(bad == 0, "%s: %u predicted blanks off", What, bad);
    }

    /* Without a tick (the vsync off), the last time with the panel stopped for
     * a third of a frame: the lock and every tick's aim are kept if the
     * period still says where row 0 is, as at the T70's rate over seconds; if
     * not, learned again from the next samples, the period kept. */
    for (int g = 0; g < 4; g++) {
        static const double gap[4] = { 1e8, 3e8, 3.6e10, 1e8 };     /* 10 s, 30 s, an hour, 10 s */
        double off;

        t += gap[g];
        p.Zero0 += g == 3 ? p.Frame / 3 : 0;
        off = fabs(PhaseOff(&ph, &p, t));
        r = Drive(&ph, &p, &t, 200, 3000, 20);
        mhz = MtsMilliHz(&ph);
        CHECK(off < 2 || g > 1 || fabs(Hz - 60) > 0.1, "%s: gap %d: row 0 predicted %.1f lines off", What, g, off);
        if (off < 2)
            CHECK(r.UnlockedAt < 0 && r.Missed == 0, "%s: gap %d: learning at tick %d, %u ticks outside the blank",
                  What, g, r.UnlockedAt, r.Missed);
        else if (off > 6)
            CHECK(r.UnlockedAt >= 0 && r.UnlockedAt < 10 && r.RelockedAt > r.UnlockedAt && r.RelockedAt < 40,
                  "%s: gap %d: learning at tick %d, locked again at %d", What, g, r.UnlockedAt, r.RelockedAt);
        CHECK(r.Samples >= 20, "%s: gap %d: only %u samples", What, g, r.Samples);
        CHECK(mhz + 3 >= want && mhz <= want + 3, "%s: gap %d: %u mHz", What, g, mhz);
        CHECK(fabs(PhaseOff(&ph, &p, t)) <= 2, "%s: gap %d: row 0 %.1f lines off", What, g, PhaseOff(&ph, &p, t));
    }

    /* The panel's phase jumps by a third of a frame (D3 and back): the
     * phase is learned again and nothing is aimed wrong for long. */
    {
        unsigned resets = ph.Resets;
        p.Zero0 += p.Frame / 3;
        r = Drive(&ph, &p, &t, 300, 3000, 20);
        CHECK(ph.Resets > resets, "%s: a phase jump is not learned again", What);
        CHECK(ph.Locked && r.LockedAt >= 0, "%s: no lock after a phase jump", What);
        CHECK(r.Missed <= 4, "%s: after a phase jump %u ticks outside the blank", What, r.Missed);
        CHECK(fabs(PhaseOff(&ph, &p, t)) <= 2, "%s: after a phase jump row 0 %.1f lines off", What,
              PhaseOff(&ph, &p, t));
    }

    /* One wild sample (a read held up 300 us) does not lose the lock. */
    {
        mts_s64 now = (mts_s64)t;
        unsigned row;
        while ((row = PanelRow(&p, (double)now)) < MTS_EDGE_ROWS || row + MTS_EDGE_ROWS > ACTIVE)
            now += 1000;
        (void)MtsPhaseSample(&ph, now + 3000, PanelRow(&p, (double)now));
        CHECK(ph.Locked, "%s: one outlier lost the lock", What);
    }
}

static void TestPhaseEdges(void)
{
    MTS_PHASE ph;

    memset(&ph, 0, sizeof(ph));
    MtsPhaseInit(&ph, ACTIVE, TOTAL, 166667);
    CHECK(MtsPhaseSample(&ph, 1000, 3) == 0 && ph.Skipped == 1, "a row at the top is not used");
    CHECK(MtsPhaseSample(&ph, 1000, ACTIVE - 2) == 0 && ph.Skipped == 2, "a row at the bottom is not used");
    CHECK(ph.Samples == 0, "skipped rows placed a row 0");
    MtsPhaseInit(&ph, ACTIVE, TOTAL, 7);
    CHECK(ph.Nominal == 166667, "an implausible nominal period becomes 60 Hz");
    MtsPhaseInit(&ph, ACTIVE, ACTIVE, 166667);
    CHECK(ph.Total > ph.Active, "a total no larger than the picture");
    ph.FrameQ8 = (mts_s64)166589 << 8;
    CHECK(MtsMilliHz(&ph) == 60028, "166589 x 100 ns is 60.028 Hz, got %u", MtsMilliHz(&ph));

    /* Row 0 where a period measured over ten frames puts it: 4174 frames on
     * the frames in between are counted for sure, 4176 on not. */
    for (int far = 0; far < 2; far++) {
        MtsPhaseInit(&ph, ACTIVE, TOTAL, 166589);
        ph.Samples = ph.Locked = 1;
        ph.FrameFrames = 10;
        (void)MtsPhaseSample(&ph, (far ? 4176 : 4174) * 166589ll + MtsRowTime(&ph, 0, 700), 700);
        CHECK(ph.Locked == !far && ph.Anchor == (far ? 4176 : 4174) * 166589ll, "%d frames on: locked %u",
              far ? 4176 : 4174, ph.Locked);
    }
}

static void TestAim(void)
{
    MTS_PHASE ph;
    mts_s64 frame = 166589, row1412, a;

    memset(&ph, 0, sizeof(ph));
    MtsPhaseInit(&ph, ACTIVE, TOTAL, 166667);
    ph.FrameQ8 = frame << 8;
    ph.Anchor = 1000000;
    ph.Locked = 1;
    row1412 = MtsRowTime(&ph, 0, 1412);
    CHECK(row1412 > 1412 * 99 && row1412 < 1412 * 100, "row 1412 at %lld", (long long)row1412);
    /* Early in a frame: this frame's row. */
    a = MtsAim(&ph, ph.Anchor + 5000, 1412, 6000);
    CHECK(a == ph.Anchor + row1412, "this frame's blank: %lld", (long long)(a - ph.Anchor));
    /* Too close to it: the next frame's. */
    a = MtsAim(&ph, ph.Anchor + row1412 - 5000, 1412, 6000);
    CHECK(a == ph.Anchor + frame + row1412, "the next frame's blank: %lld", (long long)(a - ph.Anchor));
    /* Past it, frames later and before the anchor. */
    a = MtsAim(&ph, ph.Anchor + 10 * frame + row1412 + 1, 1412, 0);
    CHECK(a == ph.Anchor + 11 * frame + row1412, "eleven frames on: %lld", (long long)(a - ph.Anchor));
    a = MtsAim(&ph, ph.Anchor - 3 * frame + 10, 1412, 6000);
    CHECK(a == ph.Anchor - 3 * frame + row1412, "before the anchor: %lld", (long long)(a - ph.Anchor));
    CHECK(MtsFrameZero(&ph, ph.Anchor - 1) == ph.Anchor - frame, "the frame before the anchor");
    CHECK(MtsFrameZero(&ph, ph.Anchor + frame) == ph.Anchor + frame, "a frame's own row 0");
}

/* ---- the flips ---- */

#define FB      0x7E000000ull
static const mts_u64 BackPa[3] = { 0x81000000ull, 0x82000000ull, 0x83000000ull };

static void TestFlipScenarios(void)
{
    MTS_FLIPS f;
    mts_u64 pa = 0;
    mts_u32 i, j;

    MtsFlipsInit(&f, FB, BackPa, 3, 0);
    CHECK(f.Shown.Buf == MTS_BUF_FB && f.Shown.Pa == FB && f.Pending.Buf == MTS_BUF_NONE, "starts on the framebuffer");
    CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_NOTHING, "nothing to latch");

    i = MtsPickBack(&f);
    CHECK(i == 0, "first back buffer %u", i);
    CHECK(MtsPickBack(&f) == MTS_NO_BACK, "a second copy while one is written");
    CHECK(MtsFilled(&f, i, 0x1000, 1, 11) == 1 && f.Pending.Buf == MTS_BUF_BACK && f.Pending.Pa == BackPa[0],
          "filled is pending");
    CHECK(MtsNewest(&f) == &f.Pending, "a frame that waits is the newest");
    CHECK(MtsLatch(&f, 0, &pa) == MTS_LATCH_DEFER && f.Shown.Buf == MTS_BUF_FB && f.Deferred == 1,
          "outside the blank: deferred");
    CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && pa == BackPa[0] && f.Shown.Seq == 1 &&
              f.Shown.FlipAddr == 0x1000 && f.Shown.Tick == 11 && f.Pending.Buf == MTS_BUF_NONE,
          "in the blank: written");
    CHECK(MtsNewest(&f) == &f.Shown, "and none waiting, the one shown");

    i = MtsPickBack(&f);
    CHECK(i == 1, "not the one shown: %u", i);
    CHECK(MtsFilled(&f, i, 0x2000, 2, 0) == 1, "second filled");
    j = MtsPickBack(&f);
    CHECK(j == 2, "neither shown nor pending: %u", j);
    CHECK(MtsFilled(&f, j, 0x3000, 3, 0) == 1 && f.Pending.Buf == MTS_BUF_BACK + 2 && f.Replaced == 1,
          "a newer frame replaces the pending one");
    CHECK(MtsPickBack(&f) == 1, "the replaced one is free again");
    MtsFillAbandon(&f, 1);
    CHECK(f.Filling == MTS_NO_BACK, "abandoned");

    /* Two back buffers, one shown and one pending: none to copy into. */
    MtsFlipsInit(&f, FB, BackPa, 2, 0);
    (void)MtsFilled(&f, MtsPickBack(&f), 0x1000, 1, 0);
    (void)MtsLatch(&f, 1, &pa);
    CHECK(MtsFreeBack(&f) == 1 && f.Filling == MTS_NO_BACK, "looked for, not taken");
    i = MtsPickBack(&f);
    CHECK(i == 1 && MtsFreeBack(&f) == MTS_NO_BACK, "one copy at a time");
    (void)MtsFilled(&f, i, 0x2000, 2, 0);
    CHECK(MtsFreeBack(&f) == MTS_NO_BACK && f.NoBack == 0, "none to wake the copy thread for");
    CHECK(MtsPickBack(&f) == MTS_NO_BACK && f.NoBack == 1, "two buffers, both in use");
    CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && MtsFreeBack(&f) == 0, "the blank frees one");

    /* A copy of an older flip finishing after a newer one was queued in
     * place is dropped. */
    MtsFlipsInit(&f, FB, BackPa, 3, 0);
    i = MtsPickBack(&f);
    MtsQueueDirect(&f, 0x90000000ull, 0x5000, 5, 0xABC, 0);
    CHECK(MtsFilled(&f, i, 0x4000, 4, 0) == 0 && f.Pending.Buf == MTS_BUF_DIRECT && f.Pending.Seq == 5 &&
              f.Filling == MTS_NO_BACK,
          "a stale copy is dropped");
    CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && pa == 0x90000000ull, "the primary is shown");
    i = MtsPickBack(&f);
    CHECK(MtsFilled(&f, i, 0x4000, 4, 0) == 0, "older than the one shown is dropped");
    i = MtsPickBack(&f);
    CHECK(MtsFilled(&f, i, 0x6000, (mts_s32)0x80000000u + 6, 0) == 0, "far older (the sequence wraps)");
    CHECK(MtsOlder(0x7FFFFFFF, (mts_s32)0x80000000u) && !MtsOlder((mts_s32)0x80000000u, 0x7FFFFFFF),
          "sequence numbers wrap");

    /* The same primary again needs no write, in the blank or not. */
    MtsQueueDirect(&f, 0x90000000ull, 0x5000, 7, 0xABC, 0);
    CHECK(MtsLatch(&f, 0, &pa) == MTS_LATCH_SAME && f.Shown.Seq == 7 && f.Same == 1, "the same buffer");

    /* Its pages go: the caller must move OVL first. */
    MtsQueueDirect(&f, 0x91000000ull, 0x6000, 8, 0xDEF, 0);
    CHECK(MtsForget(&f, 0xDEF) == 0 && f.Pending.Buf == MTS_BUF_NONE, "a pending primary forgotten");
    CHECK(MtsForget(&f, 0xABC) == 1, "the shown primary must be moved off");
    CHECK(MtsForget(&f, 0) == 0, "no owner");
    MtsToFb(&f);
    CHECK(f.Shown.Buf == MTS_BUF_FB && f.Shown.Pa == FB && f.Pending.Buf == MTS_BUF_NONE && f.Shown.Owner == 0,
          "back on the framebuffer");
    CHECK(MtsForget(&f, 0xABC) == 0, "forgotten once on the framebuffer");
    CHECK(MtsPickBack(&f) == 0, "every back buffer free again");
    CHECK(MtsFilled(&f, 3, 0, 9, 0) == 0 && MtsFilled(&f, 1, 0, 9, 0) == 0, "a buffer not being written");
    /* Back on the framebuffer with flip 7's picture: a copy of 6 that
     * finishes now is older. */
    MtsFillAbandon(&f, 0);
    i = MtsPickBack(&f);
    CHECK(MtsFilled(&f, i, 0x6000, 6, 0) == 0, "older than the framebuffer's picture");
    i = MtsPickBack(&f);
    CHECK(MtsFilled(&f, i, 0x9000, 9, 0) == 1, "newer than it");
    /* The start: the framebuffer shows flip -5 (sequence numbers are the
     * adapter's, any value). */
    MtsFlipsInit(&f, FB, BackPa, 3, -5);
    i = MtsPickBack(&f);
    CHECK(MtsFilled(&f, i, 0x1000, -4, 0) == 1, "the first flip after the start");
}

/* Mode 2a's flips in a long random order: SetVidPnSourceAddress (copied or
 * in place), the copy thread's pick and fill, the vsync's latch in or out
 * of the blank, a primary's pages going, a fallback. */
static void TestFlipRandom(void)
{
    MTS_FLIPS f;
    mts_s32 seq = 0, wantCopy = 0, fillSeq = 0, shownSeq = 0;
    mts_u32 filling = MTS_NO_BACK;
    unsigned bad = 0, writes = 0, writesOut = 0, back = 0, older = 0, aliased = 0;

    MtsFlipsInit(&f, FB, BackPa, 3, 0);
    for (unsigned n = 0; n < 400000; n++) {
        unsigned e = Rand() % 100;
        mts_u64 pa = 0;

        if (e < 25) {
            /* A flip: one primary in three can be read in place. */
            seq++;
            if (Rand() % 3 == 0)
                MtsQueueDirect(&f, 0x90000000ull + (seq % 3) * 0x1000000ull, 0x100 + (mts_u64)seq, seq,
                               1 + (mts_u64)(seq % 3), 0);
            else
                wantCopy = seq;
        } else if (e < 45) {
            /* The copy thread starts on the newest flip to copy. */
            if (filling == MTS_NO_BACK && wantCopy != 0) {
                filling = MtsPickBack(&f);
                fillSeq = wantCopy;
                wantCopy = 0;
                if (filling != MTS_NO_BACK &&
                    (MtsIsBack(f.Shown.Buf, filling) || MtsIsBack(f.Pending.Buf, filling)))
                    aliased++;
            }
        } else if (e < 65) {
            /* ... and is done. */
            if (filling != MTS_NO_BACK) {
                int r = MtsFilled(&f, filling, 0x100 + (mts_u64)fillSeq, fillSeq, 0);
                if (!r && !((f.Pending.Buf != MTS_BUF_NONE && MtsOlder(fillSeq, f.Pending.Seq)) ||
                            MtsOlder(fillSeq, f.Shown.Seq)))
                    bad++;
                filling = MTS_NO_BACK;
            }
        } else if (e < 95) {
            /* A vsync. */
            int in = Rand() % 2;
            mts_u32 before = f.Shown.Buf;
            int r = MtsLatch(&f, in, &pa);
            if (r == MTS_LATCH_WRITE) {
                writes++;
                if (!in)
                    writesOut++;
                if (pa != f.Shown.Pa || pa == 0)
                    bad++;
                if (f.Shown.Buf >= MTS_BUF_BACK && pa != BackPa[f.Shown.Buf - MTS_BUF_BACK])
                    bad++;
            }
            if (r == MTS_LATCH_DEFER && f.Shown.Buf != before)
                bad++;
            if (f.Shown.Buf != MTS_BUF_FB) {
                if (MtsOlder(f.Shown.Seq, shownSeq))
                    older++;
                shownSeq = f.Shown.Seq;
            }
        } else if (e < 99) {
            /* A primary's pages go: off the screen, a frame waiting kept. */
            if (MtsForget(&f, 1 + Rand() % 3))
                MtsShownGone(&f);
        } else {
            /* Back to the framebuffer (bugcheck, D3, a fallback undone). */
            MtsToFb(&f);
        }
        /* After every event. */
        if (f.Filling != filling || MtsOlder(MtsNewest(&f)->Seq, f.Shown.Seq))
            bad++;
        if (filling != MTS_NO_BACK && (MtsIsBack(f.Shown.Buf, filling) || MtsIsBack(f.Pending.Buf, filling)))
            aliased++;
        if (f.Pending.Buf == MTS_BUF_FB || (f.Shown.Buf == MTS_BUF_FB) != (f.Shown.Pa == FB))
            back++;
        if (f.Pending.Buf >= MTS_BUF_BACK && f.Pending.Pa != BackPa[f.Pending.Buf - MTS_BUF_BACK])
            bad++;
        if (f.Pending.Buf >= MTS_BUF_BACK && f.Pending.Pa == FB)
            back++;
    }
    CHECK(aliased == 0, "a buffer written while OVL reads it or is to read it: %u times", aliased);
    CHECK(back == 0, "the framebuffer as a back buffer: %u times", back);
    CHECK(writesOut == 0, "%u of %u writes outside the blank", writesOut, writes);
    CHECK(older == 0, "the screen went back to an older flip %u times", older);
    CHECK(bad == 0, "%u inconsistencies", bad);
    CHECK(writes > 10000 && f.Deferred > 10000 && f.Replaced > 1000, "the run covered little: %u writes", writes);
}

/* ---- the copy into a back buffer ---- */

/* Where logical pixel (x, y) of the desktop lands on a panel of Sw x Sh
 * turned by Deg: the Basic Display Driver sample's GetRowStart and
 * GetPitches (tests/rotate-host has them transcribed). */
static void RefPoint(unsigned Deg, unsigned Sw, unsigned Sh, unsigned X, unsigned Y, unsigned *C, unsigned *R)
{
    switch (Deg) {
    case 0:   *C = X;           *R = Y;           break;
    case 90:  *C = Y;           *R = Sh - 1 - X;  break;
    case 180: *C = Sw - 1 - X;  *R = Sh - 1 - Y;  break;
    default:  *C = Sw - 1 - Y;  *R = X;           break;
    }
}

static void CopyOne(unsigned Deg, unsigned Sw, unsigned Sh, long DstPitch, unsigned W, unsigned H, long SrcPitch,
                    int Expect)
{
    size_t db = (size_t)DstPitch * Sh, sb = (size_t)SrcPitch * H;
    unsigned char *dst = malloc(db), *ref = malloc(db), *src = malloc(sb);
    int r;

    for (size_t i = 0; i < sb / 4; i++)
        ((unsigned *)src)[i] = (unsigned)(i * 2654435761u) | 1u;
    memset(dst, 0xA5, db);
    memset(ref, 0xA5, db);
    r = MtsFrameCopy(Deg, dst, DstPitch, Sw, Sh, src, SrcPitch, W, H);
    CHECK(r == Expect, "deg %u %ux%u into %ux%u: returned %d", Deg, W, H, Sw, Sh, r);
    if (r) {
        unsigned cw = Deg == 0 ? (W < Sw ? W : Sw) : W, ch = Deg == 0 ? (H < Sh ? H : Sh) : H;
        for (unsigned y = 0; y < ch; y++)
            for (unsigned x = 0; x < cw; x++) {
                unsigned c, rr;
                RefPoint(Deg, Sw, Sh, x, y, &c, &rr);
                memcpy(ref + (size_t)rr * DstPitch + (size_t)c * 4, src + (size_t)y * SrcPitch + (size_t)x * 4, 4);
            }
    }
    CHECK(memcmp(dst, ref, db) == 0, "deg %u %ux%u into %ux%u: differs from the reference", Deg, W, H, Sw, Sh);
    free(dst);
    free(ref);
    free(src);
}

static void TestCopy(void)
{
    static const unsigned degs[] = { 0, 90, 180, 270 };

    for (unsigned d = 0; d < 4; d++) {
        unsigned deg = degs[d];
        unsigned w = deg % 180 ? 5 : 7, h = deg % 180 ? 7 : 5;
        CopyOne(deg, 7, 5, 7 * 4 + 12, w, h, (long)w * 4, 1);
        CopyOne(deg, 7, 5, 7 * 4, w, h, (long)w * 4 + 20, 1);
        /* The panel's own: 2240 x 1400, the desktop turned or not. */
        CopyOne(deg, 2240, 1400, 8960, deg % 180 ? 1400 : 2240, deg % 180 ? 2240 : 1400,
                (long)(deg % 180 ? 1400 : 2240) * 4, 1);
    }
    /* At 0 the top left of a primary of another size, as the copy into the
     * framebuffer does; turned, only the matching size. */
    CopyOne(0, 7, 5, 28, 5, 3, 20, 1);
    CopyOne(0, 7, 5, 28, 9, 6, 36, 1);
    CopyOne(90, 7, 5, 28, 7, 5, 28, 0);
    CopyOne(270, 7, 5, 28, 5, 6, 20, 0);
    CopyOne(180, 7, 5, 28, 5, 7, 20, 0);
    CopyOne(45, 7, 5, 28, 7, 5, 28, 0);
    CopyOne(0, 7, 5, 28, 7, 5, 24, 0);
    CopyOne(90, 7, 5, 28, 5, 7, 16, 0);
}

/* ---- in place ---- */

static void TestDirect(void)
{
    enum { PAGES = 3070 };
    static mts_u64 pfn[PAGES];
    const mts_u64 lim = 0x100000000ull;
    mts_u32 why;

    for (unsigned i = 0; i < PAGES; i++)
        pfn[i] = 0x80000 + i;
#define WHY(...) MtsDirectWhy(__VA_ARGS__)
    why = WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0);
    CHECK(why == MTS_DIRECT_OK, "the panel's primary: %u", why);
    CHECK(WHY(pfn, PAGES, 2240, 1400, 0, 22, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_OK, "pitch from the width");
    CHECK(WHY(pfn, 3063, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_OK, "exactly its pages");
    CHECK(WHY(pfn, 3062, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_SHORT, "a page short");
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 1) == MTS_DIRECT_CACHED, "cached");
    CHECK(WHY(pfn, PAGES, 1400, 2240, 5600, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_SHAPE, "turned size");
    CHECK(WHY(pfn, PAGES, 2240, 1400, 9216, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_SHAPE, "another pitch");
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 23, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_SHAPE, "R5G6B5");
    pfn[1500] = 0x12345;
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_PAGES, "two runs");
    pfn[1500] = 0x80000 + 1500;
    pfn[3065] = 0x12345;
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_OK, "past its rows");
    for (unsigned i = 0; i < PAGES; i++)
        pfn[i] = 0xFFC00 + i;
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, lim, 0) == MTS_DIRECT_RANGE, "past 4 GB");
    CHECK(WHY(pfn, PAGES, 2240, 1400, 8960, 21, 2240, 1400, 8960, 1ull << 36, 0) == MTS_DIRECT_OK, "a wider reach");
#undef WHY
}

/* ---- the display IOMMU's slots ---- */

#define IO_BASE         0x40000000u
#define IO_SIZE         (128u << 20)
#define IO_FB_BYTES     (8960u * 1400u)
#define IO_HOLD         400000ull       /* the driver's: 40 ms */
#define IO_FRAME        166667ull       /* 60 Hz, 100 ns */

static void TestIovaWindow(void)
{
    MTI_SPACE s;

    CHECK(MtiRound(IO_FB_BYTES) == 192u * 65536u, "a slot: %u", MtiRound(IO_FB_BYTES));
    CHECK(MtiInit(&s, IO_BASE, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK && s.Count == 10 &&
              s.SlotBytes == 192u * 65536u,
          "128 MiB: %u slots", s.Count);
    CHECK(MtiIova(&s, 0) == IO_BASE && MtiIova(&s, 9) == IO_BASE + 9 * s.SlotBytes, "slot addresses");
    CHECK(MtiAt(&s, IO_BASE) == 0 && MtiAt(&s, IO_BASE + 2 * s.SlotBytes) == 2 && MtiAt(&s, IO_BASE + 4096) == MTI_NONE &&
              MtiAt(&s, IO_BASE + 10 * s.SlotBytes) == MTI_NONE && MtiAt(&s, FB) == MTI_NONE,
          "an address's slot");
    CHECK(MtiInit(&s, 0, 0x40000000u, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK && s.Count == MTI_MAX_SLOTS,
          "1 GiB: at most %u slots", MTI_MAX_SLOTS);
    CHECK(MtiInit(&s, IO_BASE + 4096, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_ALIGN && s.Count == 0,
          "not on 64 KiB");
    CHECK(MtiInit(&s, 0xF8000000u, IO_SIZE + 0x1000000u, FB, IO_FB_BYTES, 3) == MTI_WINDOW_RANGE, "past 4 GiB");
    CHECK(MtiInit(&s, IO_BASE, IO_SIZE, 0xFFFF0000ull, IO_FB_BYTES, 3) == MTI_WINDOW_RANGE, "framebuffer past 4 GiB");
    CHECK(MtiInit(&s, 0x78000000u, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_FB, "over the framebuffer");
    CHECK(MtiInit(&s, 0x7EBF0000u, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_FB, "over the framebuffer's end");
    CHECK(MtiInit(&s, 0x7EC00000u, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK, "right after it");
    CHECK(MtiInit(&s, IO_BASE, 4u * 192u * 65536u, FB, IO_FB_BYTES, 3) == MTI_WINDOW_SMALL,
          "no room for two primaries next to three back buffers");
    CHECK(MtiInit(&s, IO_BASE, 5u * 192u * 65536u, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK && s.Count == 5,
          "exactly room");
    CHECK(MtiInit(&s, IO_BASE, IO_SIZE, FB, 0, 3) == MTI_WINDOW_RANGE, "no framebuffer");
    /* No window: the ports stay bypassed, any physical address but 0. */
    (void)MtiInit(&s, IO_BASE + 1, IO_SIZE, FB, IO_FB_BYTES, 3);
    CHECK(MtiReadable(&s, 0x1234, 0x90000000ull) && !MtiReadable(&s, 0x1234, 0) && MtiReadable(&s, 0, FB),
          "bypassed without a window");
    CHECK(MtiTake(&s, 0x1234) == MTI_NONE && MtiFind(&s, 0x1234) == MTI_NONE, "no slot without a window");
}

static void TestIovaScenarios(void)
{
    MTI_SPACE s;
    MTS_FLIPS f;
    mts_u64 iova[3], pa = 0, p = 0x10000, q = 0x20000;
    mts_u32 i, j;

    CHECK(MtiInit(&s, IO_BASE, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK, "window");
    MtsFlipsInit(&f, FB, BackPa, 3, 0);
    /* The back buffers before the switch. */
    for (unsigned b = 0; b < 3; b++) {
        i = MtiTake(&s, b + 1);
        CHECK(i == b, "back buffer %u: slot %u", b, i);
        CHECK(!MtiReadable(&s, b + 1, MtiIova(&s, i)), "the window, physical: not memory");
        MtiMapped(&s, i, 1);
        iova[b] = MtiIova(&s, i);
    }
    CHECK(MtiTake(&s, 2) == MTI_NONE, "one slot an owner");
    CHECK(!MtiCanTranslate(&s, FB, &f), "not before the framebuffer's entry is in");
    s.FbIn = 1;
    CHECK(!MtiCanTranslate(&s, BackPa[0], &f), "not while OVL reads a back buffer");
    (void)MtsFilled(&f, MtsPickBack(&f), 0x1000, 1, 0);
    CHECK(!MtiCanTranslate(&s, FB, &f), "not with a frame waiting");
    (void)MtsLatch(&f, 1, &pa);
    CHECK(!MtiCanTranslate(&s, FB, &f), "not with a back buffer shown");
    MtsToFb(&f);
    CHECK(MtiCanTranslate(&s, FB, &f), "OVL on the framebuffer, nothing waiting");
    s.Port = MTI_PORT_TRANSLATE;
    for (unsigned b = 0; b < 3; b++)
        f.BackPa[b] = iova[b];
    CHECK(!MtiCanTranslate(&s, FB, &f), "already translating");

    /* A primary: not readable while its entries go in, then only its own. */
    i = MtiTake(&s, p);
    CHECK(i == 3, "the first free slot: %u", i);
    CHECK(!MtiReadable(&s, p, MtiIova(&s, i)), "mapping: not yet");
    MtiMapped(&s, i, 1);
    CHECK(MtiReadable(&s, p, MtiIova(&s, i)), "ready");
    CHECK(!MtiReadable(&s, q, MtiIova(&s, i)), "not as another primary's picture");
    CHECK(!MtiReadable(&s, p, 0x90000000ull), "a physical address while translating");
    CHECK(!MtiReadable(&s, p, MtiIova(&s, i) + 4096), "inside a slot");
    CHECK(MtiReadable(&s, 0, FB), "the framebuffer");
    j = MtiTake(&s, q);
    MtiMapped(&s, j, 0);
    CHECK(s.Slot[j].State == MTI_FREE && MtiFind(&s, q) == MTI_NONE && !MtiReadable(&s, q, MtiIova(&s, j)),
          "a failed map leaves nothing");

    /* Shown, then its owner lets go. */
    MtsQueueDirect(&f, MtiIova(&s, i), 0x2000, 2, p, 0);
    CHECK(MtiUnmapWait(&s, i, &f, 1000, IO_HOLD) == MTI_BUSY, "pending: busy");
    pa = 0;
    CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && pa == MtiIova(&s, i), "shown");
    MtiShownMoved(&s, FB, pa, 1000);
    CHECK(s.Slot[i].OffAt == 0, "not off the screen");
    CHECK(MtiUnmapWait(&s, i, &f, 2000, IO_HOLD) == MTI_BUSY, "shown: busy");
    CHECK(MtsForget(&f, p) == 1, "shown");
    MtiLeave(&s, i);
    CHECK(!MtiReadable(&s, p, MtiIova(&s, i)) && MtiTake(&s, p) == MTI_NONE, "leaving: closed");
    MtiShownMoved(&s, f.Shown.Pa, FB, 5000);
    MtsToFb(&f);
    CHECK(MtiUnmapWait(&s, i, &f, 5000, IO_HOLD) == IO_HOLD, "the whole hold");
    CHECK(MtiUnmapWait(&s, i, &f, 5000 + IO_HOLD - 1, IO_HOLD) == 1, "one unit left");
    CHECK(MtiUnmapWait(&s, i, &f, 5000 + IO_HOLD, IO_HOLD) == 0, "then it may go");
    j = MtiTake(&s, q);
    CHECK(j != i, "not handed out before its entries are out: %u", j);
    MtiMapped(&s, j, 1);
    MtiLeft(&s, i);
    CHECK(s.Slot[i].State == MTI_FREE && s.Left == 1, "free");
    CHECK(MtiTake(&s, p) == i, "handed out again");
    MtiMapped(&s, i, 1);

    /* Never shown: no hold. */
    MtiLeave(&s, j);
    CHECK(MtiUnmapWait(&s, j, &f, 0, IO_HOLD) == 0, "never on the screen");
    MtiLeft(&s, j);

    /* A fault: nothing but the framebuffer, no slot handed out. */
    MtsQueueDirect(&f, MtiIova(&s, i), 0x3000, 3, p, 0);
    (void)MtsLatch(&f, 1, &pa);
    MtiFault(&s);
    CHECK(!MtiReadable(&s, p, MtiIova(&s, i)) && MtiReadable(&s, 0, FB), "only the framebuffer after a fault");
    CHECK(MtiTake(&s, q) == MTI_NONE, "no slot after a fault");
    CHECK(!MtiCanBypass(&s, MtiIova(&s, i), &f), "not while OVL reads a slot");
    MtiShownMoved(&s, f.Shown.Pa, FB, 9000);
    MtsToFb(&f);
    MtsQueueDirect(&f, MtiIova(&s, i), 0x4000, 4, p, 0);
    CHECK(!MtiCanBypass(&s, FB, &f), "not with a slot waiting");
    (void)MtsForget(&f, p);
    CHECK(MtiCanBypass(&s, FB, &f), "OVL on the framebuffer");
    s.Port = MTI_PORT_BYPASS;
    CHECK(!MtiCanBypass(&s, FB, &f) && !MtiCanTranslate(&s, FB, &f), "bypassed, failed: no way back");
    CHECK(!MtiReadable(&s, p, MtiIova(&s, i)) && MtiReadable(&s, p, 0x90000000ull),
          "bypassed: physical addresses, never the window");
    CHECK(MtiUsed(&s) == 4, "three back buffers and one primary: %u", MtiUsed(&s));
}

typedef struct {
    MTI_SPACE S;
    MTS_FLIPS F;
    mts_u64 Ent[MTI_MAX_SLOTS];     /* the IOMMU's entries: whose pages, 0 none */
    mts_u64 Ovl, Prev, PrevUntil;   /* what OVL reads, and what it may still be reading until when */
    mts_u64 Now;
} IO_MODEL;

/* Whether an address OVL reads now has something behind it. */
static int IoBacked(const IO_MODEL *M, mts_u64 Addr)
{
    mts_u32 i;

    if (M->S.Port == MTI_PORT_BYPASS)
        return Addr != 0 && !MtiInWindow(&M->S, Addr);
    if (Addr == FB)
        return M->S.FbIn;
    i = MtiAt(&M->S, Addr);
    return i != MTI_NONE && M->Ent[i] != 0;
}

static void IoWrite(IO_MODEL *M, mts_u64 Pa)
{
    MtiShownMoved(&M->S, M->Ovl, Pa, M->Now);
    if (Pa != M->Ovl) {
        M->Prev = M->Ovl;
        M->PrevUntil = M->Now + IO_FRAME;   /* a write late in the blank: one more frame */
    }
    M->Ovl = Pa;
}

#define IO_PRIMS 8

static unsigned IoFaults;

/* One run of N events with the given hold; returns the violations. */
static unsigned IoRun(unsigned N, mts_u64 Hold, unsigned FaultPer100k, unsigned *Direct, unsigned *Removed)
{
    IO_MODEL m;
    mts_u64 own[IO_PRIMS], scan[IO_PRIMS];
    mts_u32 leaving[IO_PRIMS];
    int mapped[IO_PRIMS];
    mts_s32 seq = 0, wantCopy = 0, fillSeq = 0;
    mts_u32 filling = MTS_NO_BACK;
    unsigned bad = 0;

    memset(&m, 0, sizeof(m));
    (void)MtiInit(&m.S, IO_BASE, 7u * 192u * 65536u, FB, IO_FB_BYTES, 3);  /* 3 back buffers, 4 primaries */
    MtsFlipsInit(&m.F, FB, BackPa, 3, 0);
    m.Ovl = FB;
    m.Now = 1;
    for (unsigned k = 0; k < IO_PRIMS; k++) {
        own[k] = 0x10000 + 0x100 * (mts_u64)k;
        scan[k] = 0;
        mapped[k] = 0;
        leaving[k] = MTI_NONE;
    }
    for (unsigned b = 0; b < 3; b++) {
        mts_u32 i = MtiTake(&m.S, b + 1);
        m.Ent[i] = b + 1;
        MtiMapped(&m.S, i, 1);
    }
    m.S.FbIn = 1;
    for (unsigned n = 0; n < N; n++) {
        unsigned e = Rand() % 1000, k = Rand() % IO_PRIMS;
        mts_u64 pa = 0;

        m.Now += Rand() % (unsigned)(IO_FRAME / 2);
        if (e < 60) {
            /* VidMm maps a primary (SyncTake's rule: only while translating). */
            if (!mapped[k] && leaving[k] == MTI_NONE) {
                mapped[k] = 1;
                scan[k] = 0;
                if (m.S.Port == MTI_PORT_TRANSLATE) {
                    mts_u32 i = MtiTake(&m.S, own[k]);
                    if (i != MTI_NONE) {
                        int ok = Rand() % 20 != 0;
                        if (m.Ent[i] != 0)
                            bad++;      /* handed out with entries still in */
                        if (ok)
                            m.Ent[i] = own[k];
                        MtiMapped(&m.S, i, ok);
                        if (ok)
                            scan[k] = MtiIova(&m.S, i);
                    }
                } else if (k % 2 == 0) {
                    scan[k] = 0x90000000ull + ((mts_u64)k << 24);    /* contiguous below 4 GB */
                }
            }
        } else if (e < 110) {
            /* VidMm unmaps one: its frame dropped, OVL moved off (another's
             * frame waiting kept), the slot closed. */
            if (mapped[k]) {
                mts_u32 i;
                mapped[k] = 0;
                scan[k] = 0;
                if (MtsForget(&m.F, own[k])) {
                    MtsShownGone(&m.F);
                    IoWrite(&m, FB);
                }
                i = MtiFind(&m.S, own[k]);
                MtiLeave(&m.S, i);
                leaving[k] = i;
            }
        } else if (e < 200) {
            /* MwScanUnmap's wait, and the entries out. */
            if (leaving[k] != MTI_NONE) {
                mts_u32 i = leaving[k];
                mts_u64 w = MtiUnmapWait(&m.S, i, &m.F, m.Now, Hold);
                mts_u64 a = MtiIova(&m.S, i);
                if (w == MTI_BUSY) {
                    bad++;
                } else if (w == 0) {
                    if (m.Ovl == a || (m.Prev == a && m.Now < m.PrevUntil) ||
                        (m.F.Pending.Buf != MTS_BUF_NONE && m.F.Pending.Pa == a))
                        bad++;  /* OVL may still read it */
                    m.Ent[i] = 0;
                    MtiLeft(&m.S, i);
                    leaving[k] = MTI_NONE;
                    (*Removed)++;
                }
            }
        } else if (e < 450) {
            /* A flip: in place if its address is readable, else copied.
             * After a fault the scan-out copies every flip (Fallback, mode
             * 0), whatever the ports do. */
            seq++;
            if (!m.S.Failed && mapped[k] && scan[k] != 0 && Rand() % 8 != 0 &&
                MtiReadable(&m.S, own[k], scan[k])) {
                MtsQueueDirect(&m.F, scan[k], 0x100 + (mts_u64)seq, seq, own[k], 0);
                (*Direct)++;
            } else {
                wantCopy = seq;
            }
        } else if (e < 550) {
            if (filling == MTS_NO_BACK && wantCopy != 0) {
                filling = MtsPickBack(&m.F);
                fillSeq = wantCopy;
                wantCopy = 0;
            }
        } else if (e < 650) {
            if (filling != MTS_NO_BACK) {
                (void)MtsFilled(&m.F, filling, 0x100 + (mts_u64)fillSeq, fillSeq, 0);
                filling = MTS_NO_BACK;
            }
        } else if (e < 990) {
            /* A vsync, in the blank or not. */
            if (MtsLatch(&m.F, (int)(Rand() % 2), &pa) == MTS_LATCH_WRITE) {
                if (!IoBacked(&m, pa))
                    bad++;
                IoWrite(&m, pa);
            }
        } else if (e < 995) {
            /* The ports: to translation, or back after a fault, in a blank
             * after OVL's last frame from the old address. */
            if (m.Now >= m.PrevUntil) {
                if (MtiCanTranslate(&m.S, m.Ovl, &m.F)) {
                    m.S.Port = MTI_PORT_TRANSLATE;
                    for (unsigned b = 0; b < 3; b++)
                        m.F.BackPa[b] = MtiIova(&m.S, MtiFind(&m.S, b + 1));
                } else if (m.S.Failed && MtiCanBypass(&m.S, m.Ovl, &m.F)) {
                    m.S.Port = MTI_PORT_BYPASS;
                    for (unsigned b = 0; b < 3; b++)
                        m.F.BackPa[b] = BackPa[b];
                }
            }
        } else if (Rand() % 100000 < FaultPer100k * 200) {
            /* A fault, and the fallback's move to the framebuffer. */
            if (m.S.Port == MTI_PORT_TRANSLATE && !m.S.Failed) {
                IoFaults++;
                MtiFault(&m.S);
                MtsToFb(&m.F);
                IoWrite(&m, FB);
                filling = MTS_NO_BACK;
                m.F.Filling = MTS_NO_BACK;
                wantCopy = 0;
            }
        }
        /* After every event: what OVL reads, may still read, and is to
         * read next, has entries behind it. */
        if (!IoBacked(&m, m.Ovl) || (m.Now < m.PrevUntil && m.Prev != 0 && !IoBacked(&m, m.Prev)))
            bad++;
        if (m.F.Pending.Buf != MTS_BUF_NONE && !IoBacked(&m, m.F.Pending.Pa))
            bad++;
        if (m.S.Failed && m.F.Pending.Buf == MTS_BUF_DIRECT)
            bad++;
        for (mts_u32 i = 0; i < m.S.Count; i++)
            if (m.S.Slot[i].State == MTI_READY && m.Ent[i] != m.S.Slot[i].Owner)
                bad++;
        if (MtiAt(&m.S, FB) != MTI_NONE)
            bad++;
    }
    return bad;
}

static void TestIovaRandom(void)
{
    unsigned direct = 0, removed = 0, bad = 0, faulty = 0, d2 = 0, r2 = 0;

    for (unsigned run = 0; run < 20; run++)
        bad += IoRun(40000, IO_HOLD, 0, &direct, &removed);
    for (unsigned run = 0; run < 20; run++)
        faulty += IoRun(40000, IO_HOLD, 2, &d2, &r2);
    CHECK(bad == 0, "%u violations with the hold", bad);
    CHECK(faulty == 0, "%u violations with faults", faulty);
    CHECK(direct > 20000 && removed > 5000 && IoFaults >= 5, "the run covered little: %u in place, %u slots emptied, %u faults",
          direct, removed, IoFaults);
    bad = 0;
    for (unsigned run = 0; run < 20; run++)
        bad += IoRun(40000, 0, 0, &d2, &r2);
    CHECK(bad > 0, "without the hold the run must find OVL still reading a slot emptied");
}

/* ---- the lease's discovery (MtiBind) ---- */

#define BIND_IF_SIZE    88u             /* the INTERFACE header and seven calls, 64-bit */
#define BIND_TOKEN      0x0123456789ABCDEFull
#define ST_NO_MEMORY    ((mts_s32)0xC0000017u)
#define ST_ACCESS       ((mts_s32)0xC0000022u)      /* a user-mode open */
#define ST_DELETING     ((mts_s32)0xC0000056u)      /* STATUS_DELETE_PENDING */
#define ST_NOT_SUPP     ((mts_s32)0xC00000BBu)
#define ST_BUSY         ((mts_s32)0x80000011u)      /* STATUS_DEVICE_BUSY: a lease is held */
#define ST_NOT_READY    ((mts_s32)0xC00000A3u)      /* the owner does not own the IOMMU */
#define ST_BAD_PARAM    ((mts_s32)0xC000000Du)

/* The owner as the display sees it: each call checks what must already be
 * held, and the log keeps the order (F find, O open, Q query, A acquire,
 * R release, D dereference, C close). */
typedef struct _FAKE_OWNER {
    char Log[32];
    unsigned Len;
    mts_u32 Paths;
    mts_s32 FindSt, OpenSt, QuerySt, AcquireSt;
    MTI_IFACE If;
    int Open, Refs, Lease, Bad;
    mts_u64 FbPa, Released;
    mts_u32 FbBytes;
} FAKE_OWNER;

static void FoLog(FAKE_OWNER *F, char C)
{
    if (F->Len + 1 < sizeof(F->Log)) {
        F->Log[F->Len++] = C;
        F->Log[F->Len] = 0;
    }
}

static mts_s32 FoFind(void *Ctx, mts_u32 *Paths)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'F');
    *Paths = f->FindSt >= 0 ? f->Paths : 0;
    return f->FindSt;
}

static mts_s32 FoOpen(void *Ctx)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'O');
    f->Bad += f->Open != 0;
    if (f->OpenSt >= 0)
        f->Open = 1;
    return f->OpenSt;
}

/* A query that succeeds takes a reference, which only a dereference the
 * interface provides can give back. */
static mts_s32 FoQuery(void *Ctx, MTI_IFACE *If)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'Q');
    f->Bad += !f->Open || f->Refs != 0;
    if (f->QuerySt < 0)
        return f->QuerySt;
    *If = f->If;
    f->Refs = f->If.Deref ? 1 : 0;
    return f->QuerySt;
}

static mts_s32 FoAcquire(void *Ctx, mts_u64 FbPa, mts_u32 FbBytes, mts_u64 *Token, mts_u32 *Base, mts_u32 *Size)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'A');
    f->Bad += !f->Open || f->Refs != 1 || f->Lease;
    f->FbPa = FbPa;
    f->FbBytes = FbBytes;
    if (f->AcquireSt < 0)
        return f->AcquireSt;
    f->Lease = 1;
    *Token = BIND_TOKEN;
    *Base = 0x10000000u;
    *Size = 0x8000000u;
    return f->AcquireSt;
}

static void FoRelease(void *Ctx, mts_u64 Token)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'R');
    f->Bad += !f->Open || f->Refs != 1 || !f->Lease;
    f->Lease = 0;
    f->Released = Token;
}

static void FoDeref(void *Ctx)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'D');
    f->Bad += !f->Open || f->Refs != 1 || f->Lease;
    f->Refs = 0;
}

static void FoClose(void *Ctx)
{
    FAKE_OWNER *f = (FAKE_OWNER *)Ctx;
    FoLog(f, 'C');
    f->Bad += !f->Open || f->Refs != 0 || f->Lease;
    f->Open = 0;
}

static void TestBind(void)
{
    static const struct {
        const char *What;
        mts_u32 Paths;
        mts_s32 FindSt, OpenSt, QuerySt, AcquireSt;
        mts_u32 Size, Version;
        int Calls, Deref;
        mts_s32 St;
        mts_u32 Step;
        const char *Log;
    } c[] = {
        {"no owner started", 0, 0, 0, 0, 0, BIND_IF_SIZE, 1, 1, 1, MTI_ST_NOT_FOUND, MTI_BIND_FIND, "F"},
        {"two owners", 2, 0, 0, 0, 0, BIND_IF_SIZE, 1, 1, 1, MTI_ST_CONFIG, MTI_BIND_FIND, "F"},
        {"the list refused", 1, ST_NO_MEMORY, 0, 0, 0, BIND_IF_SIZE, 1, 1, 1, ST_NO_MEMORY, MTI_BIND_FIND, "F"},
        {"the open refused", 1, 0, ST_ACCESS, 0, 0, BIND_IF_SIZE, 1, 1, 1, ST_ACCESS, MTI_BIND_OPEN, "FO"},
        {"the owner going away", 1, 0, ST_DELETING, 0, 0, BIND_IF_SIZE, 1, 1, 1, ST_DELETING, MTI_BIND_OPEN, "FO"},
        {"no such interface", 1, 0, 0, ST_NOT_SUPP, 0, BIND_IF_SIZE, 1, 1, 1, ST_NOT_SUPP, MTI_BIND_QUERY, "FOQC"},
        {"a shorter interface", 1, 0, 0, 0, 0, BIND_IF_SIZE - 8, 1, 1, 1, MTI_ST_NOINTERFACE, MTI_BIND_SHAPE,
         "FOQDC"},
        {"version 2", 1, 0, 0, 0, 0, BIND_IF_SIZE, 2, 1, 1, MTI_ST_NOINTERFACE, MTI_BIND_SHAPE, "FOQDC"},
        {"a call missing", 1, 0, 0, 0, 0, BIND_IF_SIZE, 1, 0, 1, MTI_ST_NOINTERFACE, MTI_BIND_SHAPE, "FOQDC"},
        {"no dereference", 1, 0, 0, 0, 0, BIND_IF_SIZE, 1, 1, 0, MTI_ST_NOINTERFACE, MTI_BIND_SHAPE, "FOQC"},
        {"a lease held already", 1, 0, 0, 0, ST_BUSY, BIND_IF_SIZE, 1, 1, 1, ST_BUSY, MTI_BIND_ACQUIRE, "FOQADC"},
        {"the firmware's table in use", 1, 0, 0, 0, ST_NOT_READY, BIND_IF_SIZE, 1, 1, 1, ST_NOT_READY,
         MTI_BIND_ACQUIRE, "FOQADC"},
        {"the framebuffer refused", 1, 0, 0, 0, ST_BAD_PARAM, BIND_IF_SIZE, 1, 1, 1, ST_BAD_PARAM, MTI_BIND_ACQUIRE,
         "FOQADC"},
        {"bound", 1, 0, 0, 0, 0, BIND_IF_SIZE, 1, 1, 1, 0, MTI_BIND_DONE, "FOQA"},
        {"bound, a longer interface", 1, 0, 0, 0, 0, BIND_IF_SIZE + 16, 1, 1, 1, 0, MTI_BIND_DONE, "FOQA"},
    };

    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        FAKE_OWNER f;
        MTI_BIND_IO io = {&f, FoFind, FoOpen, FoQuery, FoAcquire, FoRelease, FoDeref, FoClose};
        MTI_BIND b;
        mts_s32 st;

        memset(&f, 0, sizeof(f));
        memset(&b, 0xA5, sizeof(b));
        f.Paths = c[i].Paths;
        f.FindSt = c[i].FindSt;
        f.OpenSt = c[i].OpenSt;
        f.QuerySt = c[i].QuerySt;
        f.AcquireSt = c[i].AcquireSt;
        f.If.Size = c[i].Size;
        f.If.Version = c[i].Version;
        f.If.Calls = c[i].Calls;
        f.If.Deref = c[i].Deref;
        st = MtiBind(&io, BIND_IF_SIZE, FB, IO_FB_BYTES, &b);
        CHECK(st == c[i].St && b.Step == c[i].Step, "%s: status %08X step %u", c[i].What, (unsigned)st, b.Step);
        CHECK(strcmp(f.Log, c[i].Log) == 0 && f.Bad == 0, "%s: calls %s, %d out of order", c[i].What, f.Log, f.Bad);
        CHECK(b.Paths == (c[i].FindSt < 0 ? 0 : c[i].Paths), "%s: %u paths", c[i].What, b.Paths);
        if (st < 0) {
            CHECK(!f.Open && f.Refs == 0 && !f.Lease, "%s: left held: open %d, references %d, lease %d", c[i].What,
                  f.Open, f.Refs, f.Lease);
            CHECK(b.Token == 0 && b.Base == 0 && b.Size == 0, "%s: a window without a lease", c[i].What);
            if (c[i].Step >= MTI_BIND_SHAPE)
                CHECK(b.If.Version == c[i].Version && b.If.Size == c[i].Size, "%s: the interface not kept for the record",
                      c[i].What);
            continue;
        }
        CHECK(f.Open && f.Refs == 1 && f.Lease, "%s: not held", c[i].What);
        CHECK(f.FbPa == FB && f.FbBytes == IO_FB_BYTES, "%s: the framebuffer asked for", c[i].What);
        CHECK(b.Token == BIND_TOKEN && b.Base == 0x10000000u && b.Size == 0x8000000u, "%s: the lease", c[i].What);
        /* The stop, then the next start's bind. */
        MtiBindDrop(&io, 1, b.Token, 1);
        CHECK(strcmp(f.Log, "FOQARDC") == 0 && f.Bad == 0 && f.Released == BIND_TOKEN, "%s: given back as %s",
              c[i].What, f.Log);
        CHECK(!f.Open && f.Refs == 0 && !f.Lease, "%s: still held after the drop", c[i].What);
        f.Len = 0;
        st = MtiBind(&io, BIND_IF_SIZE, FB, IO_FB_BYTES, &b);
        CHECK(st == 0 && strcmp(f.Log, "FOQA") == 0 && f.Bad == 0, "%s: bound again: %08X %s", c[i].What,
              (unsigned)st, f.Log);
        MtiBindDrop(&io, 1, b.Token, 1);
    }
}

/* Every window the owner hands out (mtkvcu's mmu_core.c, mmu_disp_acquire:
 * 128 MiB at the first 256 MiB step from 0x10000000 that leaves out the
 * framebuffer) holds the slots, wherever the GOP framebuffer is. */
static void TestOwnerWindows(void)
{
    unsigned given = 0, refused = 0, places = 0;

    for (mts_u64 fb = 0; fb + IO_FB_BYTES <= 0x100000000ull; fb += 0x100000u) {
        mts_u64 len = ((mts_u64)IO_FB_BYTES + 4095u) & ~4095ull, w;
        MTI_SPACE s;
        mts_u32 why;

        places++;
        for (w = 0x10000000ull; w + 0x8000000ull <= 0x100000000ull; w += 0x10000000ull)
            if (w + 0x8000000ull <= fb || w >= fb + len)
                break;
        if (w + 0x8000000ull > 0x100000000ull)
            continue;
        given++;
        why = MtiInit(&s, (mts_u32)w, 0x8000000u, fb, IO_FB_BYTES, 3);
        if (why != MTI_WINDOW_OK || s.Count != 10) {
            refused++;
            if (refused <= 4)
                CHECK(0, "the owner's window %08llX for a framebuffer at %08llX: why %u, %u slots", w, fb, why, s.Count);
        }
    }
    /* A 12 MiB framebuffer overlaps at most two of the fifteen steps. */
    CHECK(given == places && places > 4000 && refused == 0, "%u places, %u windows given, %u refused", places, given,
          refused);
}

/* ---- direct and independent flip ---- */

/* What a flip's allocation is to the scan-out: shown (in place or copied)
 * or not at all. */
static void TestFlipWhy(void)
{
    const mts_u64 bytes = (mts_u64)8960 * 1400;
    static const mts_u32 shown[] = {0, 21, 22};
    static const mts_u32 refused[] = {20, 23, 24, 25, 31, 32, 33, 35, 113, 0xFFFFFFFFu};
    unsigned bad = 0, inPlace = 0;

    for (unsigned k = 0; k < sizeof(shown) / sizeof(shown[0]); k++)
        CHECK(MtsFlipWhy(shown[k], 2240, 1400, 8960, bytes) == MTS_FLIP_OK, "format %u shown", shown[k]);
    for (unsigned k = 0; k < sizeof(refused) / sizeof(refused[0]); k++)
        CHECK(MtsFlipWhy(refused[k], 2240, 1400, 8960, bytes) == MTS_FLIP_FORMAT, "format %u refused",
              refused[k]);
    CHECK(MtsFlipWhy(21, 0, 1400, 8960, bytes) == MTS_FLIP_EMPTY && MtsFlipWhy(21, 2240, 0, 8960, bytes) ==
              MTS_FLIP_EMPTY, "no columns, no rows");
    CHECK(MtsFlipWhy(21, 2240, 1400, 8959, bytes) == MTS_FLIP_PITCH, "rows one byte short");
    CHECK(MtsFlipWhy(21, 2240, 1400, 9024, (mts_u64)9024 * 1400) == MTS_FLIP_OK, "a wider pitch");
    CHECK(MtsFlipWhy(21, 2240, 1400, 8960, bytes - 1) == MTS_FLIP_SHORT, "one byte past the allocation");
    CHECK(MtsFlipWhy(21, 1400, 2240, 5632, (mts_u64)5632 * 2240) == MTS_FLIP_OK, "turned, copied");
    CHECK(MtsFlipWhy(21, 640, 480, 2560, (mts_u64)2560 * 480) == MTS_FLIP_OK, "smaller, copied");
    CHECK(MtsFlipWhy(21, 1000, 0xFFFFu, 0xFFFFFFFFu, bytes) == MTS_FLIP_SHORT, "no overflow");
    /* Whatever OVL may read in place is shown. */
    for (unsigned n = 0; n < 200000; n++) {
        mts_u32 w = Rand() % 3000, h = Rand() % 3000, pitch = Rand() % 2 ? w * 4 : Rand() % 16000;
        mts_u32 fmt = Rand() % 4 ? 21 + Rand() % 2 : Rand() % 120;
        mts_u32 pages = Rand() % 8000;
        if (Rand() % 4 == 0) {
            w = 2240;
            h = 1400;
            pitch = 8960;
            pages = 3063 + Rand() % 4;
        }
        if (MtsShapeWhy(pages, w, h, pitch, fmt, 2240, 1400, 8960, 0) == MTS_DIRECT_OK) {
            inPlace++;
            bad += MtsFlipWhy(fmt, w, h, pitch, (mts_u64)pages << 12) != MTS_FLIP_OK;
        }
    }
    CHECK(bad == 0 && inPlace > 10000, "%u read in place but refused, of %u", bad, inPlace);
    /* Which allocations get an address OVL can read when mapped. */
    CHECK(MtsFlippable(0x2) && MtsFlippable(0x10) && MtsFlippable(0x2 | 0x1) && MtsFlippable(0x10 | 0x1),
          "a primary, a shared buffer marked for direct flip");
    CHECK(!MtsFlippable(0) && !MtsFlippable(0x1) && !MtsFlippable(0x4 | 0x8) && !MtsFlippable(0x1 | 0x4),
          "nothing else");
    /* What a copy reads from memory and not from the CPU's caches: the
     * whole buffer, within its pages; nothing of one only the CPU writes. */
    CHECK(MtsStaleBytes(0x2, bytes, 3063) == bytes && MtsStaleBytes(0x10 | 0x1, bytes, 4000) == bytes &&
          MtsStaleBytes(0x2, bytes, 0) == bytes, "all of what the GPU drew");
    CHECK(MtsStaleBytes(0x2, bytes, 3062) == (mts_u64)3062 << 12 &&
          MtsStaleBytes(0x2, ~0ull, 0x100000u) == 1ull << 32, "not past its pages");
    CHECK(MtsStaleBytes(0x8, bytes, 3063) == 0 && MtsStaleBytes(0x2 | 0x8, bytes, 0) == 0, "the CPU's own");
}

/* DWM's primaries and an application's, all of the framebuffer's shape,
 * each in a slot of the display IOMMU's window: flipped in place in turn,
 * the application's swap chain made again, the ones that find no slot
 * copied, and one of another format not shown. */
static void TestDirectFlip(void)
{
    MTI_SPACE s;
    MTS_FLIPS f;
    mts_u64 dwm[3], app[4], extra = 0x50000, pa = 0, now = 1000, shown = FB;
    mts_u32 i, slot[4];
    mts_s32 seq = 0;
    const mts_u32 pages = (mts_u32)(((mts_u64)8960 * 1400 + 4095) >> 12);

    CHECK(MtiInit(&s, IO_BASE, IO_SIZE, FB, IO_FB_BYTES, 3) == MTI_WINDOW_OK && s.Count == 10, "ten slots");
    MtsFlipsInit(&f, FB, BackPa, 3, 0);
    for (unsigned b = 0; b < 3; b++) {
        i = MtiTake(&s, b + 1);
        MtiMapped(&s, i, 1);
        f.BackPa[b] = MtiIova(&s, i);
    }
    s.FbIn = 1;
    s.Port = MTI_PORT_TRANSLATE;
    for (unsigned k = 0; k < 3; k++) {
        dwm[k] = 0x10000 + 0x100 * (mts_u64)k;
        CHECK(MtsShapeWhy(pages, 2240, 1400, 8960, 21, 2240, 1400, 8960, 0) == MTS_DIRECT_OK, "DWM's shape");
        i = MtiTake(&s, dwm[k]);
        MtiMapped(&s, i, 1);
    }
    for (unsigned k = 0; k < 4; k++) {
        app[k] = 0x20000 + 0x100 * (mts_u64)k;
        CHECK(MtsShapeWhy(pages, 2240, 1400, 8960, 22, 2240, 1400, 8960, 0) == MTS_DIRECT_OK, "the app's shape");
        slot[k] = MtiTake(&s, app[k]);
        MtiMapped(&s, slot[k], 1);
    }
    CHECK(slot[3] == 9 && MtiTake(&s, extra) == MTI_NONE, "the tenth slot taken, then none: copied");
    CHECK(MtsFlipWhy(22, 2240, 1400, 8960, (mts_u64)pages << 12) == MTS_FLIP_OK, "without a slot: copied");
    CHECK(MtsShapeWhy(pages, 2240, 1400, 8960, 32, 2240, 1400, 8960, 0) == MTS_DIRECT_SHAPE &&
              MtsFlipWhy(32, 2240, 1400, 8960, (mts_u64)pages << 12) == MTS_FLIP_FORMAT,
          "A8B8G8R8: neither read in place nor copied");

    /* DWM's frames, then the application's, each read in place. */
    for (unsigned n = 0; n < 12; n++) {
        mts_u64 o = n < 6 ? dwm[n % 3] : app[n % 3];
        mts_u64 a = MtiIova(&s, MtiFind(&s, o));
        CHECK(MtiReadable(&s, o, a), "flip %u readable", n);
        MtsQueueDirect(&f, a, 0x100 + (mts_u64)n, ++seq, o, 0);
        CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && pa == a, "flip %u shown in place", n);
        MtiShownMoved(&s, shown, pa, now);
        shown = pa;
        now += IO_FRAME;
    }
    /* The application's buffer on the screen goes while DWM's next frame
     * waits (the application left full screen): OVL to the framebuffer
     * with its picture, and DWM's frame still shown at the next blank. */
    {
        mts_u64 a = MtiIova(&s, MtiFind(&s, app[2]));
        mts_u64 d = MtiIova(&s, MtiFind(&s, dwm[1]));
        mts_s32 dwmSeq;
        CHECK(f.Shown.Buf == MTS_BUF_DIRECT && f.Shown.Owner == app[2] && f.Shown.Pa == a, "the app's shown");
        MtsQueueDirect(&f, d, 0x180, dwmSeq = ++seq, dwm[1], 0);
        CHECK(MtsForget(&f, app[2]) == 1, "OVL reads the app's buffer");
        MtsShownGone(&f);
        MtiShownMoved(&s, shown, FB, now);
        shown = FB;
        CHECK(f.Shown.Buf == MTS_BUF_FB && f.Pending.Buf == MTS_BUF_DIRECT && f.Pending.Seq == dwmSeq,
              "DWM's frame kept");
        now += IO_FRAME;
        CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE && pa == d && f.Shown.Seq == dwmSeq, "and shown");
        MtiShownMoved(&s, shown, pa, now);
        shown = pa;
        /* The application's buffer is mapped again for the next frames. */
        i = MtiFind(&s, app[2]);
        MtiLeave(&s, i);
        now += IO_HOLD;
        CHECK(MtiUnmapWait(&s, i, &f, now, IO_HOLD) == 0, "its slot free to go");
        MtiLeft(&s, i);
        slot[2] = MtiTake(&s, app[2]);
        MtiMapped(&s, slot[2], 1);
        CHECK(slot[2] == i, "and taken again: %u", slot[2]);
    }

    /* The application's swap chain goes (a resize): its buffers off the
     * screen with DWM's next frame, then out of the window. */
    {
        mts_u64 a = MtiIova(&s, MtiFind(&s, dwm[0]));
        MtsQueueDirect(&f, a, 0x200, ++seq, dwm[0], 0);
        CHECK(MtsLatch(&f, 1, &pa) == MTS_LATCH_WRITE, "DWM again");
        MtiShownMoved(&s, shown, pa, now);
        shown = pa;
    }
    for (unsigned k = 0; k < 4; k++) {
        CHECK(MtsForget(&f, app[k]) == 0, "not on the screen");
        MtiLeave(&s, slot[k]);
    }
    CHECK(MtiTake(&s, extra) == MTI_NONE, "no slot while they leave");
    for (unsigned k = 0; k < 4; k++)
        CHECK(MtiUnmapWait(&s, slot[k], &f, now, IO_HOLD) != MTI_BUSY, "app buffer %u not busy", k);
    now += IO_HOLD;
    for (unsigned k = 0; k < 4; k++) {
        CHECK(MtiUnmapWait(&s, slot[k], &f, now, IO_HOLD) == 0, "app buffer %u may go", k);
        MtiLeft(&s, slot[k]);
    }
    /* The new swap chain: the same slots. */
    for (unsigned k = 0; k < 3; k++) {
        i = MtiTake(&s, app[k] + 0x1000);
        CHECK(i == slot[k], "new buffer %u in slot %u: %u", k, slot[k], i);
        MtiMapped(&s, i, 1);
        CHECK(MtiReadable(&s, app[k] + 0x1000, MtiIova(&s, i)) && !MtiReadable(&s, app[k], MtiIova(&s, i)),
              "readable as the new buffer only");
    }
    CHECK(MtiTake(&s, extra) == slot[3], "the extra one now finds a slot");
}

/* ---- the lease's life (MTI_LIFE) ---- */

/* iommu_mt6789.c's handling of each event, against the fake owner: the
 * start's bind and the watch (MtdIoStart, MtdIoWatch), an arrival, the
 * worker (LateWork), a power change (MtdIoLet), the owner's query-remove,
 * removal and cancel (TargetCb, Going), and the stop (MtdIoQuiet,
 * MtdIoStop). The ports and slots are left to the model further on. */
typedef struct {
    MTI_LIFE L;
    FAKE_OWNER F;
    MTI_BIND_IO Io;
    int Bound, Queued, Target, Paused, Scanning, Spun;
    mts_u32 StartPaths;
    unsigned Binds, Drops;
} RIG;

static void RigInit(RIG *R, mts_u32 Owners)
{
    memset(R, 0, sizeof(*R));
    R->Io.Ctx = &R->F;
    R->Io.Find = FoFind;
    R->Io.Open = FoOpen;
    R->Io.Query = FoQuery;
    R->Io.Acquire = FoAcquire;
    R->Io.Release = FoRelease;
    R->Io.Deref = FoDeref;
    R->Io.Close = FoClose;
    R->F.Paths = Owners;
    R->F.If.Size = BIND_IF_SIZE;
    R->F.If.Version = 1;
    R->F.If.Calls = 1;
    R->F.If.Deref = 1;
    R->Scanning = 1;
}

static int RigBind(RIG *R, mts_u32 *Paths)
{
    MTI_BIND b;
    mts_s32 st;

    R->F.Len = 0;
    st = MtiBind(&R->Io, BIND_IF_SIZE, FB, IO_FB_BYTES, &b);
    if (Paths != NULL)
        *Paths = b.Paths;
    if (st < 0)
        return 0;
    R->Bound = 1;
    R->Binds++;
    return 1;
}

static void RigDrop(RIG *R)
{
    if (!R->Bound)
        return;
    MtiBindDrop(&R->Io, 1, BIND_TOKEN, 1);
    R->Bound = 0;
    R->Drops++;
}

static void RigArrive(RIG *R)
{
    if (MtiLifeArrived(&R->L))
        R->Queued = 1;
}

static void RigStart(RIG *R)
{
    MtiLifeStart(&R->L, 1, 0);
    if (RigBind(R, &R->StartPaths)) {
        MtiLifeStart(&R->L, 1, 1);
        R->Target = 1;
    }
}

static void RigWatch(RIG *R)
{
    if (!R->Bound && R->StartPaths == 0 && R->F.Paths != 0)
        RigArrive(R);
}

static void RigWork(RIG *R)
{
    for (unsigned n = 0; R->Queued; n++) {
        if (n == 4) {
            R->Spun = 1;        /* the worker would go round for ever */
            R->Queued = 0;
            break;
        }
        if (MtiLifeWork(&R->L, R->Paused, R->Scanning, R->Bound, R->Target)) {
            int ok = RigBind(R, NULL);
            if (ok)
                R->Target = 1;
            MtiLifeBound(&R->L, ok);
        }
        R->Queued = R->L.State == MTI_LIFE_QUEUED;
    }
}

static void RigPower(RIG *R, int On)
{
    R->Paused = !On;
    if (MtiLifePower(&R->L, On))
        R->Queued = 1;
}

/* Going: the lease handed back before the callback returns. */
static void RigQueryRemove(RIG *R)
{
    (void)MtiLifeGoing(&R->L);
    RigDrop(R);
}

/* The removal complete (after a query-remove, or a surprise removal):
 * the registration ends; Back: an owner is there again already. */
static void RigRemoved(RIG *R, mts_u32 Back)
{
    (void)MtiLifeGoing(&R->L);
    RigDrop(R);
    R->Target = 0;
    R->F.Paths = Back;
    if (Back != 0)
        RigArrive(R);
}

static void RigCancelled(RIG *R)
{
    R->Target = 0;
    RigArrive(R);
}

static void RigStop(RIG *R)
{
    MtiLifeStop(&R->L);
    R->Target = 0;
    RigWork(R);
    R->Queued = 0;
    RigDrop(R);
}

/* What must hold after every event. */
static int RigOk(const RIG *R)
{
    const FAKE_OWNER *f = &R->F;

    if (f->Bad != 0 || R->Spun)
        return 0;
    if (R->Bound != (f->Open && f->Refs == 1 && f->Lease))
        return 0;
    if (!R->Bound && (f->Open || f->Refs != 0 || f->Lease))
        return 0;
    if (R->L.State == MTI_LIFE_BOUND && !R->Bound)
        return 0;
    if (R->Bound && R->L.State != MTI_LIFE_BOUND && R->L.State != MTI_LIFE_OFF)
        return 0;
    if (R->L.State == MTI_LIFE_QUEUED && !R->Queued)
        return 0;
    return R->Binds - R->Drops == (unsigned)R->Bound;
}

static void TestLife(void)
{
    RIG r;
    unsigned len;

    /* The owner there before the adapter starts: the start binds, an
     * arrival after it changes nothing. */
    RigInit(&r, 1);
    RigStart(&r);
    RigWatch(&r);
    CHECK(r.Bound && r.L.State == MTI_LIFE_BOUND && !r.Queued && r.Target && RigOk(&r), "before the start: bound, %u",
          r.L.State);
    RigArrive(&r);
    RigWork(&r);
    CHECK(r.Binds == 1 && r.L.Arrivals == 1 && r.L.Binds == 0 && RigOk(&r), "a late arrival with the lease held");
    RigStop(&r);
    CHECK(!r.Bound && r.Drops == 1 && r.L.State == MTI_LIFE_OFF && RigOk(&r), "the stop gives it back");

    /* The owner after the start: nothing held until it arrives, then the
     * worker binds. */
    RigInit(&r, 0);
    RigStart(&r);
    RigWatch(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_WAITING && !r.Queued && strcmp(r.F.Log, "F") == 0 && RigOk(&r),
          "after the start: waiting, %u, %s", r.L.State, r.F.Log);
    r.F.Paths = 1;
    RigArrive(&r);
    CHECK(r.Queued && r.L.State == MTI_LIFE_QUEUED && !r.Bound, "the arrival queues the worker");
    RigArrive(&r);
    CHECK(r.Queued && r.L.State == MTI_LIFE_QUEUED && r.L.Arrivals == 2, "a second arrival queues nothing more");
    RigWork(&r);
    CHECK(r.Bound && r.L.State == MTI_LIFE_BOUND && r.L.Binds == 1 && r.Target && strcmp(r.F.Log, "FOQA") == 0 &&
              RigOk(&r),
          "bound late: %u, %s", r.L.State, r.F.Log);
    RigStop(&r);
    CHECK(!r.Bound && RigOk(&r), "stopped");

    /* Between the start's look and the watch: the watch sees it. */
    RigInit(&r, 0);
    RigStart(&r);
    r.F.Paths = 1;
    RigWatch(&r);
    RigWork(&r);
    CHECK(r.Bound && r.L.Binds == 1 && RigOk(&r), "arrived before the watch: bound");
    RigStop(&r);

    /* The start found the owner and failed (a lease held elsewhere): not
     * tried again until it arrives again. */
    RigInit(&r, 1);
    r.F.AcquireSt = ST_BUSY;
    RigStart(&r);
    RigWatch(&r);
    CHECK(!r.Bound && !r.Queued && r.L.State == MTI_LIFE_WAITING && RigOk(&r), "busy at the start: waiting");
    r.F.AcquireSt = 0;
    RigArrive(&r);
    RigWork(&r);
    CHECK(r.Bound && RigOk(&r), "bound at the next arrival");
    RigStop(&r);

    /* Arrival during D3: deferred, bound in D0. */
    RigInit(&r, 0);
    RigStart(&r);
    RigWatch(&r);
    RigPower(&r, 0);
    r.F.Paths = 1;
    RigArrive(&r);
    RigWork(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_DEFERRED && r.L.Deferred == 1 && !r.Queued && strcmp(r.F.Log, "F") == 0 &&
              RigOk(&r),
          "in D3: deferred, the owner untouched since the start: %u %s", r.L.State, r.F.Log);
    RigArrive(&r);
    CHECK(r.L.State == MTI_LIFE_DEFERRED && !r.Queued, "a second arrival in D3");
    RigPower(&r, 0);
    CHECK(!r.Queued, "D3 again: nothing");
    RigPower(&r, 1);
    CHECK(r.Queued && r.L.State == MTI_LIFE_QUEUED, "D0: queued");
    RigPower(&r, 0);
    RigWork(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_DEFERRED && r.L.Deferred == 2 && RigOk(&r),
          "out of D0 again before the worker ran: deferred again");
    RigPower(&r, 1);
    RigWork(&r);
    CHECK(r.Bound && r.L.State == MTI_LIFE_BOUND && r.L.Binds == 1 && RigOk(&r), "D0: bound");
    RigPower(&r, 0);
    RigPower(&r, 1);
    RigWork(&r);
    CHECK(r.Binds == 1 && r.Bound && RigOk(&r), "D3 and D0 with the lease held: nothing more");
    RigStop(&r);

    /* The owner going while scanning: handed back at the query-remove,
     * so the owner can go; bound again when it comes back. */
    RigInit(&r, 1);
    RigStart(&r);
    RigWatch(&r);
    RigQueryRemove(&r);
    CHECK(!r.Bound && r.Drops == 1 && r.L.State == MTI_LIFE_WAITING && r.L.Releases == 1 && r.Target &&
              strcmp(r.F.Log + r.F.Len - 3, "RDC") == 0 && RigOk(&r),
          "query-remove: handed back, %s, still registered", r.F.Log);
    RigRemoved(&r, 0);
    CHECK(!r.Bound && !r.Target && !r.Queued && r.L.State == MTI_LIFE_WAITING && RigOk(&r), "removed: waiting");
    r.F.Paths = 1;
    RigArrive(&r);
    RigWork(&r);
    CHECK(r.Bound && r.Binds == 2 && r.L.Binds == 1 && RigOk(&r), "back: bound again");

    /* The removal cancelled: bound again at once. */
    RigQueryRemove(&r);
    RigCancelled(&r);
    CHECK(r.Queued && !r.Target, "cancelled: queued");
    RigWork(&r);
    CHECK(r.Bound && r.Binds == 3 && r.Target && RigOk(&r), "cancelled: bound again");

    /* A surprise removal: no query-remove first; handed back at the
     * removal. */
    RigRemoved(&r, 0);
    CHECK(!r.Bound && r.Drops == 3 && !r.Target && RigOk(&r), "surprise removal: handed back");

    /* The next owner's arrival before the last one's removal completes:
     * the worker waits for the removal, which binds once it is done. */
    r.F.Paths = 1;
    RigArrive(&r);
    RigWork(&r);
    CHECK(r.Bound && RigOk(&r), "bound");
    RigQueryRemove(&r);
    len = r.F.Len;
    RigArrive(&r);
    RigWork(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_WAITING && r.F.Len == len && RigOk(&r),
          "an arrival during the last owner's removal: waits, %s", r.F.Log);
    RigRemoved(&r, 1);
    RigWork(&r);
    CHECK(r.Bound && r.Target && RigOk(&r), "the removal done with the next owner there: bound");

    /* A query-remove with a bind still queued drops the bind. */
    RigQueryRemove(&r);
    RigRemoved(&r, 0);
    r.F.Paths = 1;
    RigArrive(&r);
    RigQueryRemove(&r);
    CHECK(r.L.State == MTI_LIFE_WAITING, "the queued bind dropped");
    RigWork(&r);
    CHECK(!r.Bound && !r.Queued && RigOk(&r), "the worker binds nothing");
    RigStop(&r);
    CHECK(!r.Bound && RigOk(&r) && r.F.Bad == 0, "stopped after all that");

    /* Copying (ScanIommu 0, or fallen back): an arrival binds nothing. */
    RigInit(&r, 0);
    RigStart(&r);
    r.Scanning = 0;
    r.F.Paths = 1;
    RigArrive(&r);
    RigWork(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_OFF && r.F.Len == 1 && RigOk(&r), "copying: off");
    RigArrive(&r);
    CHECK(!r.Queued, "off: arrivals do nothing");

    /* A bind that fails: nothing held, the next arrival tries again. */
    RigInit(&r, 0);
    RigStart(&r);
    r.F.Paths = 1;
    r.F.AcquireSt = ST_NOT_READY;
    RigArrive(&r);
    RigWork(&r);
    CHECK(!r.Bound && r.L.State == MTI_LIFE_WAITING && r.L.Failed == 1 && RigOk(&r), "failed: waiting");
    r.F.AcquireSt = 0;
    RigArrive(&r);
    RigWork(&r);
    CHECK(r.Bound && RigOk(&r), "the next arrival binds");

    /* Repeated arrivals and removals, D3 and D0 among them. */
    for (unsigned n = 0; n < 50; n++) {
        RigQueryRemove(&r);
        if (n % 3 == 0) {
            RigCancelled(&r);
        } else {
            RigRemoved(&r, 0);
            if (n % 4 == 1)
                RigPower(&r, 0);
            r.F.Paths = 1;
            RigArrive(&r);
        }
        RigWork(&r);
        RigPower(&r, 1);
        RigWork(&r);
        if (!r.Bound || !RigOk(&r)) {
            CHECK(0, "cycle %u: bound %d, state %u", n, r.Bound, r.L.State);
            break;
        }
    }
    CHECK(r.Binds == r.Drops + 1 && r.L.Releases >= 50 && r.F.Bad == 0, "50 cycles: %u binds, %u given back", r.Binds,
          r.Drops);
    RigStop(&r);
    CHECK(r.Binds == r.Drops && RigOk(&r), "all given back");

    /* The worker finding the lease held already binds nothing more. */
    {
        MTI_LIFE l;
        MtiLifeStart(&l, 1, 0);
        (void)MtiLifeArrived(&l);
        CHECK(MtiLifeWork(&l, 0, 1, 1, 0) == 0 && l.State == MTI_LIFE_BOUND, "held already: bound, %u", l.State);
    }
}

/* Every order of events, as the PnP manager and the power manager can
 * send them. */
static void TestLifeRandom(void)
{
    unsigned bad = 0, binds = 0, deferred = 0, cancels = 0, surprises = 0;

    for (unsigned run = 0; run < 200; run++) {
        RIG r;
        int query = 0;

        RigInit(&r, Rand() % 2);
        RigStart(&r);
        RigWatch(&r);
        for (unsigned n = 0; n < 400; n++) {
            unsigned e = Rand() % 100;
            if (e < 15) {
                if (r.F.Paths == 0) {
                    r.F.Paths = 1;
                    RigArrive(&r);
                }
            } else if (e < 45) {
                RigWork(&r);
            } else if (e < 60) {
                RigPower(&r, Rand() % 3 != 0);
            } else if (e < 70) {
                if (r.Target && !query) {
                    RigQueryRemove(&r);
                    query = 1;
                }
            } else if (e < 80) {
                if (r.Target) {
                    surprises += !query;
                    RigRemoved(&r, Rand() % 4 == 0);
                    query = 0;
                }
            } else if (e < 87) {
                if (r.Target && query) {
                    RigCancelled(&r);
                    query = 0;
                    cancels++;
                }
            } else if (e < 90) {
                r.F.AcquireSt = Rand() % 2 ? ST_BUSY : 0;
            } else {
                RigArrive(&r);
            }
            if (!RigOk(&r)) {
                if (bad++ < 4)
                    CHECK(0, "run %u event %u (%u): bound %d, state %u, queued %d, target %d", run, n, e, r.Bound,
                          r.L.State, r.Queued, r.Target);
                break;
            }
            /* Nothing of the display holds the owner after a query-remove. */
            if (query && (r.F.Open || r.F.Refs || r.F.Lease)) {
                if (bad++ < 4)
                    CHECK(0, "run %u: the owner held after its query-remove", run);
                break;
            }
        }
        binds += r.L.Binds;
        deferred += r.L.Deferred;
        RigStop(&r);
        if (!RigOk(&r) || r.Binds != r.Drops)
            bad++;
    }
    CHECK(bad == 0, "%u runs went wrong", bad);
    CHECK(binds > 1000 && deferred > 50 && cancels > 50 && surprises > 50,
          "the runs covered little: %u late binds, %u deferred, %u cancels, %u surprise removals", binds, deferred,
          cancels, surprises);
}

/* ---- the late bind and the hand-back, with the flips going on ----
 * IoRun's model with no lease at the start: the lease bound late and
 * handed back again and again, step by step as LateBind and Release take
 * them, with VidMm's maps and unmaps, the flips, the copy thread and the
 * vsyncs in between where the driver lets them run (the copy thread waits
 * on CopyLock for the whole of either, a map or an unmap on MmuLock for
 * their last part, a flip in place on the gate). After every event: OVL
 * reads, may still read and is to read only addresses with something
 * behind them; the picture on the screen never goes back to an older
 * flip; and outside a change, every primary's address is one OVL may read
 * as the ports are. At the end the newest flip is on the screen.
 * Teeth: 1, the hand-back leaves the primaries' slot addresses as they
 * are; 2, neither waits for the frame waiting before OVL goes to the
 * framebuffer. Either must fail. */

#define LATE_NONE       0u
#define LATE_BIND       1u      /* LateBind: Bind, the space published, the gate shut */
#define LATE_SLOTS      2u      /* BackSlots */
#define LATE_LATCHED    3u      /* Gate: the frame waiting shown */
#define LATE_TOFB       4u      /* MtdToFb */
#define LATE_PORTS      5u      /* SwitchPorts(TRUE) in a blank */
#define LATE_REPLAY     6u      /* Replay, then the gate open */
#define BACK_GATE       11u     /* Release: the gate shut */
#define BACK_LATCHED    12u
#define BACK_TOFB       13u
#define BACK_PORTS      14u     /* SwitchPorts(FALSE) */
#define BACK_EMPTY      15u     /* the entries out, the space emptied, Replay, the gate open, Drop */

typedef struct {
    unsigned Binds, Backs, Deferred, Direct, SlotDirect, Pics;
} LATE_COUNT;

static int lateFirst;           /* the line of a run's first violation */

#define LATE_BAD()                                                             \
    do {                                                                       \
        if (bad++ == 0 && lateFirst == 0)                                      \
            lateFirst = __LINE__;                                              \
    } while (0)

static unsigned LateRun(unsigned N, unsigned Teeth, LATE_COUNT *K)
{
    IO_MODEL m;
    RIG r;
    mts_u64 own[IO_PRIMS], scan[IO_PRIMS];
    mts_u32 leaving[IO_PRIMS];
    int mapped[IO_PRIMS];
    mts_s32 seq = 0, wantCopy = 0, fillSeq = 0, pic = 0, fbPic = 0, dropped = 0;
    mts_u32 filling = MTS_NO_BACK;
    unsigned step = LATE_NONE, bad = 0, query = 0;

    memset(&m, 0, sizeof(m));
    MtsFlipsInit(&m.F, FB, BackPa, 3, 0);
    m.S.Fb = FB;                /* no lease: the space is empty, the ports bypassed */
    m.Ovl = FB;
    m.Now = 1;
    for (unsigned k = 0; k < IO_PRIMS; k++) {
        own[k] = 0x10000 + 0x100 * (mts_u64)k;
        scan[k] = 0;
        mapped[k] = 0;
        leaving[k] = MTI_NONE;
    }
    RigInit(&r, 0);
    RigStart(&r);
    RigWatch(&r);
    for (unsigned n = 0; n < N; n++) {
        unsigned e = Rand() % 1000, k = Rand() % IO_PRIMS;
        int copyHeld = step != LATE_NONE;       /* LateBind and Release hold CopyLock throughout */
        int leavingAny = 0;
        mts_u64 pa = 0;

        for (unsigned j = 0; j < IO_PRIMS; j++)
            leavingAny |= leaving[j] != MTI_NONE;
        m.Now += Rand() % (unsigned)(IO_FRAME / 2);
        if (e < 50) {
            /* MwScanMap (MtdIoMap while translating). */
            if (!mapped[k] && leaving[k] == MTI_NONE) {
                mapped[k] = 1;
                scan[k] = 0;
                if (m.S.Port == MTI_PORT_TRANSLATE) {
                    mts_u32 i = MtiTake(&m.S, own[k]);
                    if (i != MTI_NONE) {
                        if (m.Ent[i] != 0)
                            LATE_BAD();
                        m.Ent[i] = own[k];
                        MtiMapped(&m.S, i, 1);
                        scan[k] = MtiIova(&m.S, i);
                    }
                } else if (k % 2 == 0) {
                    scan[k] = 0x90000000ull + ((mts_u64)k << 24);
                }
            }
        } else if (e < 90) {
            /* MwScanUnmap: off the screen with its picture, the slot closed. */
            if (mapped[k]) {
                mts_u32 i = MtiFind(&m.S, own[k]);
                mapped[k] = 0;
                scan[k] = 0;
                if (m.F.Pending.Buf == MTS_BUF_DIRECT && m.F.Pending.Owner == own[k])
                    dropped = m.F.Pending.Seq;  /* its pages gone before its blank: done as it stands */
                if (MtsForget(&m.F, own[k])) {
                    fbPic = pic;
                    MtsShownGone(&m.F);
                    IoWrite(&m, FB);
                }
                if (i != MTI_NONE) {
                    MtiLeave(&m.S, i);
                    leaving[k] = i;
                }
            }
        } else if (e < 150) {
            /* MtdIoUnmap's wait (MmuLock held), the entries out. */
            if (leaving[k] != MTI_NONE) {
                mts_u32 i = leaving[k];
                mts_u64 w = MtiUnmapWait(&m.S, i, &m.F, m.Now, IO_HOLD);
                if (w == MTI_BUSY) {
                    LATE_BAD();
                } else if (w == 0) {
                    m.Ent[i] = 0;
                    MtiLeft(&m.S, i);
                    leaving[k] = MTI_NONE;
                }
            }
        } else if (e < 400) {
            /* A flip: in place if readable now (never while the gate is
             * shut), else to the copy thread. In D3 it is copied into the
             * framebuffer, which OVL shows in D0. */
            int moving = m.S.Moving;
            seq++;
            if (r.Paused) {
                fbPic = pic = seq;
                wantCopy = 0;
            } else if (mapped[k] && scan[k] != 0 && MtiReadable(&m.S, own[k], scan[k])) {
                if (moving)
                    LATE_BAD();
                MtsQueueDirect(&m.F, scan[k], 0x100 + (mts_u64)seq, seq, own[k], 0);
                K->Direct++;
                K->SlotDirect += m.S.Port == MTI_PORT_TRANSLATE;
            } else {
                wantCopy = seq;
            }
        } else if (e < 470) {
            if (!copyHeld && !r.Paused && filling == MTS_NO_BACK && wantCopy != 0) {
                filling = MtsPickBack(&m.F);
                fillSeq = wantCopy;
                wantCopy = 0;
            }
        } else if (e < 540) {
            if (!copyHeld && filling != MTS_NO_BACK) {
                (void)MtsFilled(&m.F, filling, 0x100 + (mts_u64)fillSeq, fillSeq, 0);
                filling = MTS_NO_BACK;
            }
        } else if (e < 850) {
            /* A vsync. */
            if (!r.Paused) {
                mts_s32 s = m.F.Pending.Seq;
                int l = MtsLatch(&m.F, (int)(Rand() % 2), &pa);
                if (l == MTS_LATCH_WRITE || l == MTS_LATCH_SAME) {
                    /* SAME: a flip to the primary OVL reads already, whose
                     * pixels are the newer flip's. */
                    if (l == MTS_LATCH_WRITE && !IoBacked(&m, pa))
                        LATE_BAD();
                    if (s < pic)
                        LATE_BAD();
                    pic = s;
                    if (l == MTS_LATCH_WRITE) {
                        K->Pics++;
                        IoWrite(&m, pa);
                    }
                }
            }
        } else if (e < 900) {
            /* The owner, the power manager; each runs once IoLock is free. */
            unsigned what = Rand() % 6;
            if (what == 0 && r.F.Paths == 0) {
                r.F.Paths = 1;
                RigArrive(&r);
            } else if (step == LATE_NONE && what == 1 && !r.Paused) {
                /* D3: the picture into the framebuffer, OVL there. */
                if (m.F.Pending.Buf == MTS_BUF_NONE && filling == MTS_NO_BACK && m.Now >= m.PrevUntil) {
                    fbPic = pic;
                    MtiShownMoved(&m.S, m.F.Shown.Pa, FB, m.Now);
                    MtsToFb(&m.F);
                    IoWrite(&m, FB);
                    RigPower(&r, 0);
                }
            } else if (step == LATE_NONE && what == 2 && r.Paused) {
                RigPower(&r, 1);
                m.PrevUntil = m.Now;
            } else if (step == LATE_NONE && what == 3 && r.Target && !query && !leavingAny && filling == MTS_NO_BACK) {
                /* The query-remove: Going hands the lease back. */
                (void)MtiLifeGoing(&r.L);
                query = 1;
                if (r.Bound)
                    step = BACK_GATE;
            } else if (step == LATE_NONE && what == 4 && r.Target && query) {
                if (Rand() % 3 == 0) {
                    RigCancelled(&r);
                } else {
                    r.F.Paths = 0;
                    r.Target = 0;
                }
                query = 0;
            }
        } else {
            /* The worker, or the next step of what is under way. */
            if (step == LATE_NONE && r.Queued && filling == MTS_NO_BACK) {
                if (MtiLifeWork(&r.L, r.Paused, r.Scanning, r.Bound, r.Target))
                    step = LATE_BIND;
                else
                    r.Queued = r.L.State == MTI_LIFE_QUEUED;
                K->Deferred += r.L.State == MTI_LIFE_DEFERRED;
            } else if (step == LATE_BIND) {
                if (RigBind(&r, NULL)) {
                    (void)MtiInit(&m.S, IO_BASE, 7u * 192u * 65536u, FB, IO_FB_BYTES, 3);
                    m.S.FbIn = 1;
                    m.S.Moving = 1;
                    step = LATE_SLOTS;
                } else {
                    MtiLifeBound(&r.L, 0);
                    r.Queued = r.L.State == MTI_LIFE_QUEUED;
                    step = LATE_NONE;
                }
            } else if (step == LATE_SLOTS) {
                for (unsigned b = 0; b < 3; b++) {
                    mts_u32 i = MtiTake(&m.S, b + 1);
                    if (i == MTI_NONE || m.Ent[i] != 0)
                        LATE_BAD();
                    else
                        m.Ent[i] = b + 1;
                    MtiMapped(&m.S, i, 1);
                }
                step = LATE_LATCHED;
            } else if (step == LATE_LATCHED || step == BACK_LATCHED) {
                if (m.F.Pending.Buf == MTS_BUF_NONE || (Teeth & 2))
                    step++;
            } else if (step == LATE_TOFB || step == BACK_TOFB) {
                if (m.F.Pending.Buf != MTS_BUF_NONE && m.F.Pending.Seq > pic)
                    LATE_BAD();              /* a newer frame dropped: never shown */
                fbPic = pic;
                MtiShownMoved(&m.S, m.F.Shown.Pa, FB, m.Now);
                MtsToFb(&m.F);
                IoWrite(&m, FB);
                step++;
            } else if (step == LATE_PORTS) {
                if (m.Now >= m.PrevUntil) {
                    if (!MtiCanTranslate(&m.S, m.Ovl, &m.F))
                        LATE_BAD();
                    m.S.Port = MTI_PORT_TRANSLATE;
                    for (unsigned b = 0; b < 3; b++)
                        m.F.BackPa[b] = MtiIova(&m.S, MtiFind(&m.S, b + 1));
                    step = LATE_REPLAY;
                }
            } else if (step == LATE_REPLAY) {
                if (!leavingAny) {
                    for (unsigned j = 0; j < IO_PRIMS; j++) {
                        mts_u32 i;
                        if (!mapped[j] || MtiFind(&m.S, own[j]) != MTI_NONE)
                            continue;
                        scan[j] = 0;
                        i = MtiTake(&m.S, own[j]);
                        if (i == MTI_NONE)
                            continue;
                        if (m.Ent[i] != 0)
                            LATE_BAD();
                        m.Ent[i] = own[j];
                        MtiMapped(&m.S, i, 1);
                        scan[j] = MtiIova(&m.S, i);
                    }
                    m.S.Moving = 0;
                    r.Target = 1;
                    MtiLifeBound(&r.L, 1);
                    r.Queued = r.L.State == MTI_LIFE_QUEUED;
                    K->Binds++;
                    step = LATE_NONE;
                }
            } else if (step == BACK_GATE) {
                m.S.Moving = 1;
                step = r.Paused ? BACK_PORTS : BACK_LATCHED;
            } else if (step == BACK_PORTS) {
                if (m.S.Port != MTI_PORT_TRANSLATE) {
                    step = BACK_EMPTY;
                } else if (r.Paused || m.Now >= m.PrevUntil) {
                    if (!MtiCanBypass(&m.S, r.Paused ? FB : m.Ovl, &m.F))
                        LATE_BAD();
                    m.S.Port = MTI_PORT_BYPASS;
                    for (unsigned b = 0; b < 3; b++)
                        m.F.BackPa[b] = BackPa[b];
                    step = BACK_EMPTY;
                }
            } else if (step == BACK_EMPTY) {
                if (!leavingAny) {
                    for (mts_u32 i = 0; i < m.S.Count; i++) {
                        if (m.S.Slot[i].State == MTI_READY && m.S.Slot[i].Owner > 3 && !(Teeth & 1))
                            for (unsigned j = 0; j < IO_PRIMS; j++)
                                if (own[j] == m.S.Slot[i].Owner)
                                    scan[j] = 0;
                        m.Ent[i] = 0;
                    }
                    memset(&m.S, 0, sizeof(m.S));
                    m.S.Fb = FB;
                    for (unsigned j = 0; j < IO_PRIMS; j++)
                        if (mapped[j] && scan[j] == 0 && j % 2 == 0)
                            scan[j] = 0x90000000ull + ((mts_u64)j << 24);
                    RigDrop(&r);
                    K->Backs++;
                    step = LATE_NONE;
                }
            }
        }
        /* After every event. */
        if (!r.Paused) {
            if (!IoBacked(&m, m.Ovl) || (m.Now < m.PrevUntil && m.Prev != 0 && !IoBacked(&m, m.Prev)))
                LATE_BAD();
        }
        if (m.F.Pending.Buf != MTS_BUF_NONE && !IoBacked(&m, m.F.Pending.Pa))
            LATE_BAD();
        for (mts_u32 i = 0; i < m.S.Count; i++)
            if (m.S.Slot[i].State == MTI_READY && m.Ent[i] != m.S.Slot[i].Owner)
                LATE_BAD();
        if (m.S.Port == MTI_PORT_TRANSLATE && !r.Bound)
            LATE_BAD();
        if (m.S.Moving && step == LATE_NONE)
            LATE_BAD();                      /* the gate left shut */
        if (step == LATE_NONE)
            for (unsigned j = 0; j < IO_PRIMS; j++)
                if (mapped[j] && scan[j] != 0 && !MtiReadable(&m.S, own[j], scan[j]))
                    if (!(m.S.Port == MTI_PORT_TRANSLATE && MtiFind(&m.S, own[j]) == MTI_NONE && !MtiInWindow(&m.S, scan[j])))
                        LATE_BAD();          /* an address left from the other side of a change */
        if (query && (r.F.Open || r.F.Refs || r.F.Lease) && step == LATE_NONE)
            LATE_BAD();                      /* the owner still held after its query-remove returned */
        if (!RigOk(&r) && step == LATE_NONE)
            LATE_BAD();
        if (r.Paused && fbPic != pic)
            LATE_BAD();
    }
    /* Drain: no more changes; the copy thread and the vsyncs catch up. */
    for (unsigned n = 0; n < 100000 && step != LATE_NONE; n++) {
        mts_u64 pa = 0;
        int l;
        m.Now += IO_FRAME / 4;
        l = MtsLatch(&m.F, 1, &pa);
        if (l == MTS_LATCH_WRITE || l == MTS_LATCH_SAME)
            pic = m.F.Shown.Seq;
        if (l == MTS_LATCH_WRITE)
            IoWrite(&m, pa);
        if (step == LATE_LATCHED || step == BACK_LATCHED)
            step = m.F.Pending.Buf == MTS_BUF_NONE ? step + 1 : step;
        else
            break;
    }
    if (step == LATE_NONE && !r.Paused) {
        for (unsigned n = 0; n < 8; n++) {
            mts_u64 pa = 0;
            int l;
            if (filling != MTS_NO_BACK) {
                (void)MtsFilled(&m.F, filling, 0x100 + (mts_u64)fillSeq, fillSeq, 0);
                filling = MTS_NO_BACK;
            } else if (wantCopy != 0 && (filling = MtsPickBack(&m.F)) != MTS_NO_BACK) {
                fillSeq = wantCopy;
                wantCopy = 0;
                continue;
            }
            m.Now += IO_FRAME;
            l = MtsLatch(&m.F, 1, &pa);
            if (l == MTS_LATCH_WRITE || l == MTS_LATCH_SAME)
                pic = m.F.Shown.Seq;
            if (l == MTS_LATCH_WRITE)
                IoWrite(&m, pa);
        }
        if (pic != seq && dropped != seq && Teeth == 0)
            LATE_BAD();                      /* the newest flip never reached the screen */
    }
    return bad;
}

static void TestLateRandom(void)
{
    LATE_COUNT k, t;
    unsigned bad = 0, b1 = 0, b2 = 0;

    memset(&k, 0, sizeof(k));
    for (unsigned run = 0; run < 40; run++)
        bad += LateRun(40000, 0, &k);
    CHECK(bad == 0, "%u violations across late binds and hand-backs, the first at line %d", bad, lateFirst);
    CHECK(k.Binds > 400 && k.Backs > 300 && k.Deferred > 20 && k.SlotDirect > 5000 && k.Direct > k.SlotDirect,
          "the runs covered little: %u binds, %u hand-backs, %u deferred, %u in place (%u through slots)", k.Binds,
          k.Backs, k.Deferred, k.Direct, k.SlotDirect);
    memset(&t, 0, sizeof(t));
    for (unsigned run = 0; run < 40; run++)
        b1 += LateRun(40000, 1, &t);
    CHECK(b1 > 0, "leaving the primaries' slot addresses at the hand-back must be caught");
    for (unsigned run = 0; run < 40; run++)
        b2 += LateRun(40000, 2, &t);
    CHECK(b2 > 0, "going to the framebuffer with a frame waiting must be caught");
}

/* ---- colour ---- */

static void Ramp(mtc_u16 *R, double Gain, double Gamma, double Offset, int Noise)
{
    for (int i = 0; i < 256; i++) {
        double v = pow(i / 255.0, Gamma) * 65535.0 * Gain + Offset + (Noise ? Jitter(Noise) : 0);
        R[i] = (mtc_u16)(v < 0 ? 0 : v > 65535 ? 65535 : v + 0.5);
    }
}

static void TestRamps(void)
{
    mtc_u16 r[256], g[256], b[256];
    mtc_u32 gain[3];
    int k;

    Ramp(r, 1, 1, 0, 0);
    Ramp(g, 1, 1, 0, 0);
    Ramp(b, 1, 1, 0, 0);
    for (int i = 0; i < 256; i++)
        CHECK(r[i] == MtcIdentity((mtc_u32)i), "identity entry %d is %u", i, r[i]);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_IDENTITY && gain[0] == MTC_Q16_ONE, "the identity");
    Ramp(r, 1, 1, 0, 100);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_IDENTITY, "the identity, rounded");

    /* Night light: red kept, green and blue scaled. */
    {
        static const double gs[][3] = { { 1, 0.83, 0.62 }, { 1, 0.7, 0.4 }, { 1, 0.55, 0.16 }, { 0.5, 0.5, 0.5 } };
        for (unsigned n = 0; n < 4; n++) {
            Ramp(r, gs[n][0], 1, 0, 0);
            Ramp(g, gs[n][1], 1, 0, 0);
            Ramp(b, gs[n][2], 1, 0, 40);
            k = MtcRampKind(r, g, b, gain);
            CHECK(k == MTC_RAMP_GAINS, "night light %u: kind %d", n, k);
            for (int c = 0; c < 3; c++) {
                double want = gs[n][c] * 65536.0;
                CHECK(fabs(gain[c] - want) < 80, "night light %u channel %d: %u, want %.0f", n, c, gain[c], want);
                CHECK(abs((int)MtcCoefFromGain(gain[c]) - (int)(gs[n][c] * 2048 + 0.5)) <= 1,
                      "night light %u channel %d: coefficient %u", n, c, MtcCoefFromGain(gain[c]));
            }
        }
    }
    /* Shapes that are not a factor. */
    Ramp(r, 1, 1, 0, 0);
    Ramp(g, 1, 1, 0, 0);
    Ramp(b, 1, 2.2, 0, 0);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_OTHER, "a power curve");
    Ramp(b, 1, 1 / 1.8, 0, 0);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_OTHER, "a lifted curve");
    Ramp(b, 0.9, 1, 3000, 0);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_OTHER, "a black level");
    Ramp(b, 1.1, 1, 0, 0);
    CHECK(MtcRampKind(r, g, b, gain) == MTC_RAMP_OTHER, "brighter, clipped");
    Ramp(b, 1.001, 1, 0, 0);
    k = MtcRampKind(r, g, b, gain);
    CHECK(k == MTC_RAMP_IDENTITY && gain[2] <= MTC_Q16_ONE, "a hair brighter is the identity: %d %u", k, gain[2]);
    memset(b, 0, sizeof(b));
    k = MtcRampKind(r, g, b, gain);
    CHECK(k == MTC_RAMP_GAINS && gain[2] == 0, "a channel off: %d %u", k, gain[2]);
}

static void TestCcorr(void)
{
    mtc_u32 m[9] = { 2048, 0, 0, 0, 2048, 0, 0, 0, 2048 }, reg[5];
    mtc_u32 half[3] = { MTC_Q16_ONE, MTC_Q16_ONE / 2, MTC_Q16_ONE / 4 };
    MTC_CCORR base = { 0, 0x401, 0, 0, { 1, 2, 3, 4, 5 }, { 0x80000123u, 7, 9 } }, c;

    MtcPackCoef(m, reg);
    CHECK(reg[0] == 0x08000000u && reg[1] == 0 && reg[2] == 0x08000000u && reg[3] == 0 && reg[4] == 0x08000000u,
          "identity: %08X %08X %08X %08X %08X", reg[0], reg[1], reg[2], reg[3], reg[4]);
    for (int i = 0; i < 9; i++)
        m[i] = MtcCoef13(i - 4);
    MtcPackCoef(m, reg);
    CHECK(reg[0] == (0x1FFCu << 16 | 0x1FFDu) && reg[1] == (0x1FFEu << 16 | 0x1FFFu) && reg[2] == (0u << 16 | 1u) &&
              reg[3] == (2u << 16 | 3u) && reg[4] == 4u << 16,
          "packing in order: %08X %08X %08X %08X %08X", reg[0], reg[1], reg[2], reg[3], reg[4]);
    CHECK(MtcCoef13(-1) == 0x1FFF && MtcCoef13(-4096) == 0x1000 && MtcCoef13(4095) == 0xFFF, "two's complement");
    CHECK(MtcCoef13(9000) == 0xFFF && MtcCoef13(-9000) == 0x1000, "clamped");
    CHECK(MtcCoefFromGain(MTC_Q16_ONE) == 2048 && MtcCoefFromGain(MTC_Q16_ONE / 2) == 1024 &&
              MtcCoefFromGain(0) == 0 && MtcCoefFromGain(2 * MTC_Q16_ONE) == 2048,
          "factors");

    c = MtcCcorrGains(&base, half, 2240, 1400);
    CHECK(c.En == 1 && c.Cfg == 0x406 && c.Size == (2240u << 16 | 1400u) && c.Shadow == 4, "engine: EN %X CFG %X SIZE %X SHADOW %X",
          c.En, c.Cfg, c.Size, c.Shadow);
    CHECK(c.Coef[0] == 2048u << 16 && c.Coef[1] == 0 && c.Coef[2] == 1024u << 16 && c.Coef[3] == 0 &&
              c.Coef[4] == 512u << 16,
          "the diagonal: %08X %08X %08X %08X %08X", c.Coef[0], c.Coef[1], c.Coef[2], c.Coef[3], c.Coef[4]);
    CHECK(c.Offset[0] == 0 && c.Offset[1] == 0 && c.Offset[2] == 0, "offsets off");
    CHECK(base.Offset[0] == 0x80000123u, "the found state untouched");
    base.Cfg = 0x3;
    base.En = 1;
    base.Shadow = 0x5;
    c = MtcCcorrGains(&base, half, 2240, 1400);
    CHECK(c.Cfg == 0x6 && c.En == 1 && c.Shadow == 5, "from relay, 10-bit: CFG %X", c.Cfg);
}

static void TestDither(void)
{
    MTC_DITHER base, d;

    memset(&base, 0, sizeof(base));
    base.Cfg = 1;
    base.Reg[0] = 0xDEAD;
    CHECK(!MtcDitherOn(&base), "relay is not dithering");
    d = MtcDither8(&base, 2240, 1400);
    CHECK(MtcDitherOn(&d) && d.En == 1 && d.Cfg == 2 && d.Shadow == 1 && d.Size == (2240u << 16 | 1400u),
          "on: EN %X CFG %X", d.En, d.Cfg);
    CHECK(d.Reg[6 - MTC_DITHER_FIRST] == 0x3004 && d.Reg[12 - MTC_DITHER_FIRST] == 0x11 &&
              d.Reg[15 - MTC_DITHER_FIRST] == 0x20200001 && d.Reg[16 - MTC_DITHER_FIRST] == 0x20202020,
          "LK's 10 to 8 bit set");
    CHECK(d.Reg[0] == 0 && d.Reg[5 - MTC_DITHER_FIRST + 2] == 0, "the rest cleared");
    base.En = 1;
    base.Cfg = 2;
    CHECK(MtcDitherOn(&base), "found dithering");
    base.Cfg = 3;
    CHECK(!MtcDitherOn(&base), "relay wins");
    base.En = 0;
    base.Cfg = 2;
    CHECK(!MtcDitherOn(&base), "off");
}

static void TestPath(void)
{
    /* LK's scenario 0 (the colour blocks in the path) and 1 (RDMA0 straight
     * into DSI0). */
    CHECK(MtcColorPath(1, 1, 1), "scenario 0");
    CHECK(!MtcColorPath(0, 0, 0), "scenario 1");
    CHECK(!MtcColorPath(1, 1, 0), "DSI0 from RDMA0");
    CHECK(!MtcColorPath(1, 2, 1), "DITHER0 elsewhere");
    CHECK(MtcColorPath(1, 9, 1), "DITHER0 to DSI0 and more");
    CHECK(MtcClocksOn(0xFFFE98FFu, 0x16700u), "clocks on");
    CHECK(!MtcClocksOn(0x00000200u, 0x16700u), "CCORR0 gated");
}

int main(void)
{
    TestPhaseEdges();
    TestPhase(60.028, 166667, "60.028 Hz");
    TestPhase(60.0, 166667, "60 Hz");
    TestPhase(58.0, 166667, "58 Hz on a 60 Hz mode");
    TestPhase(62.5, 166667, "62.5 Hz on a 60 Hz mode");
    TestAim();
    TestFlipScenarios();
    TestFlipRandom();
    TestCopy();
    TestDirect();
    TestIovaWindow();
    TestIovaScenarios();
    TestIovaRandom();
    TestBind();
    TestOwnerWindows();
    TestFlipWhy();
    TestDirectFlip();
    TestLife();
    TestLifeRandom();
    TestLateRandom();
    TestRamps();
    TestCcorr();
    TestDither();
    TestPath();
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
