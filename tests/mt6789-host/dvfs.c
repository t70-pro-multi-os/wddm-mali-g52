// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789's operating points on the host:
 *
 *   - the table against the stock module's rules, its PCWs, springboard,
 *     settle times and power model, and the cap's power lookup;
 *   - the governor against GED's loading-based rules, and the busy time;
 *   - every change between two rows (both chip segments) against the model,
 *     in exactly the order the stock commit writes (StockPlan, written out
 *     from gpufreq_mt6789.c on its own), with the stock settle times;
 *   - refusals touching nothing, a failure at every access of a change
 *     (with and without the failing access taking effect) leaving a safe
 *     state and the next start at the fixed point, the stuck points;
 *   - the DVFS layer: the switch, set_opp, the cap, shadow mode, the
 *     governor and the power sequence together, the records' limits.
 */
#include <stdio.h>
#include "model.h"
#include "check.h"

static MT_POWER Q;

static const NTSTATUS Errs[] = { STATUS_DEVICE_BUSY, STATUS_IO_TIMEOUT, STATUS_ACCESS_DENIED,
                                 STATUS_DEVICE_HARDWARE_ERROR };

/* The GPU on at Row, from cold, as a start after a change to Row does it. */
static int Up(ULONG Row)
{
    NTSTATUS st;

    SocReset(SOC_COLD);
    memset(&Q, 0, sizeof(Q));
    SocIo(&Q.Io);
    Q.Opp = Row;
    Q.OppKept = TRUE;
    st = MtPowerOn(&Q);
    CHECK(st == STATUS_SUCCESS && SocAllOnAt(Row) && Q.Opp == Row && Soc.Violations == 0, "on at row %u: 0x%x %s",
          Row, st, Soc.FirstViolation);
    Soc.Evs = 0;
    return NT_SUCCESS(st);
}

static ULONG Sel(ULONG Uv)
{
    ULONG s = 0;
    (void)MtRailSel(Uv, &s);
    return s;
}

static ULONG Con1(ULONG Row)
{
    return MtPllCon1(MtOpp[Row].Khz, MtOpp[Row].Posdiv);
}

/* The last entry of a step in the model's record, -1 none. */
static int LastStep(ULONG Step)
{
    for (unsigned i = Soc.Steps < 1024 ? Soc.Steps : 1024; i-- > 0;)
        if (Soc.Step[i] == Step)
            return (int)i;
    return -1;
}

static unsigned CountStep(ULONG Step)
{
    unsigned n = 0;
    for (unsigned i = 0; i < Soc.Steps && i < 1024; i++)
        n += Soc.Step[i] == Step;
    return n;
}

/* ---- the tables ---- */

void TestOppTables(void)
{
    static const struct { ULONG Row, Con1; } pcw[] = {
        /* the module's ((f / 100 << posdiv << 14) / 26 + 5) / 10 */
        { 0, 0x01152762 }, { 2, 0x01149D8A }, { 7, 0x011349D9 }, { 10, 0x01128000 },
        { 11, 0x02247627 }, { 13, 0x02236C4F }, { 32, 0x021AEC4F }, { 44, 0x020F0000 },
    };
    static const USHORT mw[MT_OPP_COUNT] = {
        1077, 1055, 1025, 995, 965, 945, 916, 889, 879, 842, 799, 790, 765, 731, 707, 699, 676, 645, 622, 614, 593,
        572, 552, 544, 537, 517, 498, 491, 472, 454, 437, 430, 413, 400, 381, 358, 346, 326, 306, 293, 275, 262,
        250, 231, 213,
    };
    static const UCHAR up0[MT_OPP_COUNT] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4,
    };

    CHECK(MtOppTableValid(), "the table breaks its own rules");
    for (ULONG i = 0; i < ARRAYSIZE(pcw); i++)
        CHECK(Con1(pcw[i].Row) == pcw[i].Con1, "row %u CON1 0x%08x, the module's 0x%08x", pcw[i].Row,
              Con1(pcw[i].Row), pcw[i].Con1);
    for (ULONG i = 0; i < MT_OPP_COUNT; i++) {
        CHECK(MtVsramFor(MtOpp[i].VgpuUv) == MtOpp[i].VsramUv, "row %u VSRAM_GPU", i);
        CHECK(MtOppPowerMw(i) == mw[i], "row %u: %u mW, the module's %u", i, MtOppPowerMw(i), mw[i]);
        CHECK(MtOppSpringUp(i, MT_OPP_TOP_T) == up0[i], "row %u springboard up %u", i, MtOppSpringUp(i, 0));
        if (i >= MT_OPP_TOP)
            CHECK(MtOppSpringUp(i, MT_OPP_TOP) == MT_OPP_TOP, "row %u springboard up from 7", i);
        CHECK(MtOppSpringDown(i, MT_OPP_TOP_T) == (i < 4 ? 34 + 3 * i : 44), "row %u springboard down %u", i,
              MtOppSpringDown(i, 0));
    }
    CHECK(MtVsramFor(700000) == 750000 && MtVsramFor(756250) == 756250, "VSRAM_GPU by VGPU");
    CHECK(MtSettleUs(0, 675000, 900000) == 37 && MtSettleUs(0, 900000, 675000) == 65 &&
          MtSettleUs(1, 750000, 900000) == 26 && MtSettleUs(1, 900000, 750000) == 45 &&
          MtSettleUs(0, 700000, 700000) == 0 && MtSettleUs(1, 750000, 756250) == 8,
          "settle times");
    CHECK(MtOppTopFor(TRUE, 0x102) == MT_OPP_TOP_T && MtOppTopFor(TRUE, 0x01) == MT_OPP_TOP &&
          MtOppTopFor(TRUE, 0) == MT_OPP_TOP && MtOppTopFor(FALSE, 2) == MT_OPP_TOP,
          "the segment's top row");
    /* The cap: the fastest row within the share of the way from row 44's
     * power to the top's. */
    CHECK(MtOppCapPercent(0, 7) == 44 && MtOppCapMw(50, 7) == (213 + 889) / 2 && MtOppCapPercent(50, 7) == 23 &&
          MtOppCapPercent(100, 7) == 7 && MtOppCapPercent(150, 7) == 7,
          "cap percentages: 50%% is row %u", MtOppCapPercent(50, 7));
    for (ULONG top = 0; top < MT_OPP_COUNT + 2; top++)
        for (ULONG p = 0; p <= 101; p++) {
            const ULONG t = top < MT_OPP_FIXED ? top : MT_OPP_FIXED, c = MtOppCapPercent(p, top);
            const ULONG mwAt = 213 + (mw[t] - 213u) * (p < 100 ? p : 100) / 100;

            CHECK(MtOppCapMw(p, top) == mwAt && c >= t && c <= MT_OPP_FIXED && mw[c] <= mwAt &&
                      (c == t || mw[c - 1] > mwAt),
                  "top %u, %u%%: row %u, %u mW", top, p, c, MtOppCapMw(p, top));
        }
}

/* ---- the segment, from LK's devinfo ---- */

/* LK's atag,devinfo as the firmware republishes it: the count, then the
 * words (here word i is 0xD0000000 | i), word 30 the segment. */
static UCHAR Dv[4 + 4 * 220];

static void DvMake(ULONG Count, ULONG Segment)
{
    for (ULONG i = 0; i < sizeof(Dv) / 4; i++) {
        ULONG v = i == 0 ? Count : 0xD0000000u | (i - 1);
        if (i - 1 == MT_DEVINFO_SEGMENT)
            v = Segment;
        Dv[4 * i] = (UCHAR)v;
        Dv[4 * i + 1] = (UCHAR)(v >> 8);
        Dv[4 * i + 2] = (UCHAR)(v >> 16);
        Dv[4 * i + 3] = (UCHAR)(v >> 24);
    }
}

static ULONG TopFrom(NTSTATUS St, ULONG Len, ULONG Setting, ULONG *Source, NTSTATUS *Why)
{
    return MtDvfsTopFrom(St, Len != 0 ? Dv : NULL, Len, Setting, Source, Why);
}

void TestDevinfo(void)
{
    ULONG v, src;
    NTSTATUS why;

    /* The words as the stock provider reads them: cell offset R is word
     * R / 4, little endian; the segment cell's offset 0x78. */
    CHECK(MT_DEVINFO_SEGMENT == 0x78u / 4u && MT_DEVINFO_PTPOD16 == 66u, "devinfo indices");
    DvMake(220, 0x12345602);
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 0, &v) == STATUS_SUCCESS && v == 0xD0000000u, "devinfo: word 0 is %08x", v);
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 219, &v) == STATUS_SUCCESS && v == 0xD00000DBu, "devinfo: word 219");
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 30, &v) == STATUS_SUCCESS && v == 0x12345602u, "devinfo: word 30");
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 220, &v) == STATUS_INVALID_PARAMETER && v == 0, "devinfo: past the count");
    CHECK(MtDevinfoWord(Dv, 0, 0, &v) == STATUS_NOT_FOUND && MtDevinfoWord(NULL, 884, 0, &v) == STATUS_NOT_FOUND,
          "devinfo: empty");
    CHECK(MtDevinfoWord(Dv, 3, 0, &v) == STATUS_INVALID_PARAMETER, "devinfo: no count");
    CHECK(MtDevinfoWord(Dv, sizeof(Dv) - 1, 30, &v) == STATUS_INVALID_PARAMETER, "devinfo: count beyond the buffer");
    DvMake(31, 0x02);
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 30, &v) == STATUS_SUCCESS && v == 2 &&
          MtDevinfoWord(Dv, 4 + 4 * 31, 30, &v) == STATUS_SUCCESS &&
          MtDevinfoWord(Dv, 4 + 4 * 30, 30, &v) == STATUS_INVALID_PARAMETER,
          "devinfo: a shorter count");
    DvMake(30, 0x02);
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 30, &v) == STATUS_INVALID_PARAMETER, "devinfo: count 30 has no word 30");
    DvMake(401, 0x02);
    CHECK(MtDevinfoWord(Dv, sizeof(Dv), 30, &v) == STATUS_INVALID_PARAMETER, "devinfo: more than the stock limit");

    /* The top row: the segment's low byte, as the stock module takes it. */
    DvMake(220, 0x12345602);
    CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), MT_OPP_COUNT, &src, &why) == MT_OPP_TOP_T && why == STATUS_SUCCESS &&
          src == MT_TOP_SOURCE(MT_TOP_SEGMENT, 0x02, MT_OPP_COUNT) && src == (1u | 0x02u << 8 | MT_TOP_UNSET << 24),
          "segment 2: row 0, source %08x", src);
    DvMake(220, 0x01);
    CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), MT_OPP_COUNT, &src, &why) == MT_OPP_TOP &&
          src == MT_TOP_SOURCE(MT_TOP_SEGMENT, 0x01, MT_OPP_COUNT), "segment 1: row 7");
    for (ULONG seg = 0; seg < 0x400; seg += 0x41) {
        DvMake(220, seg);
        CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), ~0u, &src, &why) == ((seg & 0xFF) == 2 ? MT_OPP_TOP_T : MT_OPP_TOP) &&
              (src & 0xFF) == MT_TOP_SEGMENT && (src >> 8 & 0xFF) == (seg & 0xFF) && src >> 24 == 0xFF,
              "segment 0x%x", seg);
    }
    /* No DVIN, an empty buffer, a failure, a malformed buffer: row 7. */
    DvMake(220, 0x02);
    CHECK(TopFrom(STATUS_OBJECT_NAME_NOT_FOUND, sizeof(Dv), MT_OPP_COUNT, &src, &why) == MT_OPP_TOP &&
          (src & 0xFFFF) == MT_TOP_NO_DEVINFO && why == STATUS_OBJECT_NAME_NOT_FOUND, "no DVIN");
    CHECK(TopFrom(STATUS_SUCCESS, 0, MT_OPP_COUNT, &src, &why) == MT_OPP_TOP && (src & 0xFFFF) == MT_TOP_NO_DEVINFO &&
          why == STATUS_NOT_FOUND, "an empty buffer");
    CHECK(TopFrom(STATUS_UNSUCCESSFUL, sizeof(Dv), MT_OPP_COUNT, &src, &why) == MT_OPP_TOP &&
          (src & 0xFFFF) == MT_TOP_DEVINFO_BAD && why == STATUS_UNSUCCESSFUL, "DVIN failed");
    CHECK(TopFrom(STATUS_SUCCESS, 100, MT_OPP_COUNT, &src, &why) == MT_OPP_TOP && (src & 0xFFFF) == MT_TOP_DEVINFO_BAD &&
          why == STATUS_INVALID_PARAMETER, "a short buffer");
    /* Mt6789DvfsTop only lowers it. */
    CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), 3, &src, &why) == 3 && src >> 24 == 3, "setting 3 on segment 2");
    CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), 20, &src, &why) == 20, "setting 20");
    CHECK(TopFrom(STATUS_OBJECT_NAME_NOT_FOUND, 0, 3, &src, &why) == MT_OPP_TOP, "setting 3 without a segment");
    CHECK(TopFrom(STATUS_SUCCESS, sizeof(Dv), 44, &src, &why) == 44 &&
          TopFrom(STATUS_SUCCESS, sizeof(Dv), 45, &src, &why) == MT_OPP_TOP_T, "settings 44 and 45");
}

/* ---- the governor ---- */

static void Feed(MT_GOV *G, ULONG N, ULONG Util, ULONG SpanUs)
{
    for (ULONG i = 0; i < N; i++)
        MtGovSample(G, (ULONG64)SpanUs * Util / 100, SpanUs);
}

static ULONG DecideAt(ULONG Load, ULONG Cur, ULONG Ceiling)
{
    MT_GOV g;
    ULONG got = 0, r;

    memset(&g, 0, sizeof(g));
    Feed(&g, 8, Load, 2000);
    r = MtGovDecide(&g, Cur, Ceiling, MT_OPP_FIXED, &got);
    CHECK(got == Load, "load %u came out %u", Load, got);
    return r;
}

void TestGovernor(void)
{
    MT_GOV g;
    MT_LOAD l;
    ULONG64 busy = 0;

    memset(&g, 0, sizeof(g));
    CHECK(MtGovLoad(&g) == 0, "no samples");
    Feed(&g, 3, 100, 2000);
    Feed(&g, 1, 0, 2000);
    CHECK(MtGovLoad(&g) == 75, "window of four: %u", MtGovLoad(&g));
    Feed(&g, 4, 0, 2000);
    CHECK(MtGovLoad(&g) == 0, "old samples out of the window: %u", MtGovLoad(&g));
    memset(&g, 0, sizeof(g));
    Feed(&g, 1, 100, 4000);
    Feed(&g, 1, 50, 6000);
    CHECK(MtGovLoad(&g) == 62, "the oldest cut to the window: %u", MtGovLoad(&g));
    memset(&g, 0, sizeof(g));
    Feed(&g, 200, 100, 2000);
    CHECK(MtGovLoad(&g) == 100 && g.Taken == 200, "history wraps");
    MtGovSample(&g, 5000, 2000);
    CHECK(g.Util[(g.Taken - 1) % MT_GOV_HISTORY] == 100, "busy above the span");
    MtGovSample(&g, 0, 0);
    CHECK(g.Taken == 201, "an empty span is no sample");

    /* GED's four cases at row 20 (down threshold 70 * 823 / 835 = 68). */
    CHECK(DecideAt(100, 20, 7) == 17 && DecideAt(95, 20, 7) == 17, "ultra high: three up");
    CHECK(DecideAt(94, 20, 7) == 19 && DecideAt(70, 20, 7) == 19, "high: one up");
    CHECK(DecideAt(69, 20, 7) == 20, "between: stays");
    CHECK(DecideAt(68, 20, 7) == 21 && DecideAt(20, 20, 7) == 21, "low: one down");
    CHECK(DecideAt(19, 20, 7) == 21 && DecideAt(0, 20, 7) == 21, "ultra low: one down");
    /* The last row's threshold is the row before's: 70 * 390 / 415 = 65. */
    CHECK(DecideAt(66, 44, 7) == 44 && DecideAt(65, 43, 7) == 44, "row 44's threshold");
    CHECK(DecideAt(0, 44, 7) == 44 && DecideAt(100, 8, 7) == 7 && DecideAt(100, 31, 30) == 30 &&
          DecideAt(100, 1, 0) == 0, "kept within the ceiling and the floor");
    CHECK(DecideAt(100, 5, 7) == 7 && DecideAt(0, 5, 7) == 7, "above the ceiling: to it");

    /* Busy time across chains. */
    memset(&l, 0, sizeof(l));
    CHECK(MtLoadBusy(&l, 100, &busy) && busy == 0, "no chain");
    MtLoadRun(&l, 100);
    CHECK(MtLoadBusy(&l, 130, &busy) && busy == 30, "running");
    MtLoadRun(&l, 120);
    MtLoadIdle(&l, 150);
    MtLoadIdle(&l, 170);
    CHECK(MtLoadBusy(&l, 400, &busy) && busy == 50 && (l.Seq & 1) == 0, "ended: %llu", (unsigned long long)busy);
    MtLoadRun(&l, 500);
    MtLoadIdle(&l, 490);
    CHECK(MtLoadBusy(&l, 600, &busy) && busy == 50, "an end before its start counts nothing");
    /* A writer that never finishes (interrupted by this reader): the
     * reader gives up instead of spinning. */
    l.Seq = 7;
    busy = 1234;
    CHECK(!MtLoadBusy(&l, 700, &busy) && busy == 1234, "a writer in the middle");
}

/* ---- the stock commit, written out from gpufreq_mt6789.c ---- */

typedef struct {
    int Kind;
    ULONG A, B;
} PLAN_EV;

/* The events of a commit from row From to row To on a chip whose working
 * table starts at row Top, and the time it waits. The regulator core does
 * not write a selector set to the value it has, so a rail that does not
 * move is not written. */
static int StockPlan(ULONG From, ULONG To, ULONG Top, PLAN_EV *Out, unsigned long long *Us)
{
    int num = (int)(MT_OPP_COUNT - Top), up[MT_OPP_COUNT], down[MT_OPP_COUNT], n = 0;
    int cur = (int)(From - Top), tgt = (int)(To - Top);
    const MT_OPP *w = &MtOpp[Top];
    unsigned int cur_volt = w[cur].VgpuUv, cur_vsram = w[cur].VsramUv;

    *Us = 0;
    /* __gpufreq_set_springboard, unsigned as there. */
    for (int s = 0; s < num; s++) {
        for (int d = 0; d < num; d++)
            if ((unsigned int)(w[d].VsramUv - w[s].VgpuUv) <= MT_BUCK_DIFF_UV) {
                up[s] = d;
                break;
            }
        for (int d = num - 1; d >= 0; d--)
            if ((unsigned int)(w[s].VsramUv - w[d].VgpuUv) <= MT_BUCK_DIFF_UV) {
                down[s] = d;
                break;
            }
    }
#define VOLT(vgpu_new, vsram_new)                                                                          \
    do {                                                                                                   \
        unsigned int t1, t2;                                                                               \
        if ((vgpu_new) > cur_volt) {                                                                       \
            t1 = ((vgpu_new) - cur_volt) / 8000 + 9;                                                       \
            t2 = ((vsram_new) - cur_vsram) / 8000 + 8;                                                     \
            if ((vsram_new) != cur_vsram) {                                                                \
                Out[n].Kind = EV_SEL, Out[n].A = 1, Out[n].B = Sel(vsram_new), n++;                        \
            }                                                                                              \
            Out[n].Kind = EV_SEL, Out[n].A = 0, Out[n].B = Sel(vgpu_new), n++;                             \
        } else {                                                                                           \
            t1 = (cur_volt - (vgpu_new)) / 4000 + 9;                                                       \
            t2 = (cur_vsram - (vsram_new)) / 4000 + 8;                                                     \
            Out[n].Kind = EV_SEL, Out[n].A = 0, Out[n].B = Sel(vgpu_new), n++;                             \
            if ((vsram_new) != cur_vsram) {                                                                \
                Out[n].Kind = EV_SEL, Out[n].A = 1, Out[n].B = Sel(vsram_new), n++;                        \
            }                                                                                              \
        }                                                                                                  \
        *Us += t1 > t2 ? t1 : t2;                                                                          \
    } while (0)
#define FREQ(f_old, f_new)                                                                                 \
    do {                                                                                                   \
        const MT_OPP *o_ = &w[tgt];                                                                        \
        ULONG pcw_ = MtPllCon1(o_->Khz, o_->Posdiv) & 0x3FFFFFu;                                          \
        if (w[cur].Posdiv != o_->Posdiv) {                                                                 \
            if ((f_new) > (f_old)) {                                                                       \
                Out[n].Kind = EV_HOP, Out[n].A = pcw_, n++;                                                \
                Out[n].Kind = EV_CON1, Out[n].A = (o_->Posdiv << 24) | pcw_, n++;                          \
            } else {                                                                                       \
                Out[n].Kind = EV_CON1, Out[n].A = (o_->Posdiv << 24) | (MtPllCon1(w[cur].Khz, w[cur].Posdiv) & 0x3FFFFFu), n++; \
                Out[n].Kind = EV_HOP, Out[n].A = pcw_, n++;                                                \
            }                                                                                              \
            *Us += 20;                                                                                     \
        } else {                                                                                           \
            Out[n].Kind = EV_HOP, Out[n].A = pcw_, n++;                                                    \
        }                                                                                                  \
    } while (0)

    /* __gpufreq_generic_commit_gpu */
    if (w[tgt].Khz == w[cur].Khz)
        return 0;
    if (w[tgt].Khz > w[cur].Khz) {
        int sb_cur = cur;
        while (w[tgt].VgpuUv != cur_volt) {
            int sb = tgt > up[sb_cur] ? tgt : up[sb_cur];
            VOLT(w[sb].VgpuUv, w[sb].VsramUv);
            sb_cur = sb;
            cur_volt = w[sb].VgpuUv;
            cur_vsram = w[sb].VsramUv;
        }
        FREQ(w[cur].Khz, w[tgt].Khz);
    } else {
        int sb_cur = cur;
        FREQ(w[cur].Khz, w[tgt].Khz);
        while (w[tgt].VgpuUv != cur_volt) {
            int sb = tgt < down[sb_cur] ? tgt : down[sb_cur];
            VOLT(w[sb].VgpuUv, w[sb].VsramUv);
            sb_cur = sb;
            cur_volt = w[sb].VgpuUv;
            cur_vsram = w[sb].VsramUv;
        }
    }
#undef VOLT
#undef FREQ
    return n;
}

void TestOppChanges(void)
{
    static const ULONG tops[2] = { MT_OPP_TOP_T, MT_OPP_TOP };
    PLAN_EV want[64];
    int pairs = 0, steps = 0;

    for (int t = 0; t < 2; t++) {
        ULONG top = tops[t];
        for (ULONG from = top; from < MT_OPP_COUNT; from++)
            for (ULONG to = top; to < MT_OPP_COUNT; to++) {
                unsigned long long us, us0;
                int n, same;
                NTSTATUS st;

                if (!Up(from))
                    return;
                us0 = Soc.Us;
                n = StockPlan(from, to, top, want, &us);
                st = MtPowerSetOpp(&Q, to, top);
                pairs++;
                CHECK(st == STATUS_SUCCESS && Q.Opp == to && Q.On && !Q.OppFault && SocAllOnAt(to) &&
                          Q.Hz == MtPllHz(Con1(to)),
                      "top %u, %u to %u: 0x%x", top, from, to, st);
                CHECK(Soc.Violations == 0, "top %u, %u to %u: %s", top, from, to, Soc.FirstViolation);
                same = (int)Soc.Evs == n;
                for (int i = 0; same && i < n; i++)
                    same = Soc.Ev[i].Kind == want[i].Kind && Soc.Ev[i].A == want[i].A &&
                           (want[i].Kind != EV_SEL || Soc.Ev[i].B == want[i].B);
                CHECK(same, "top %u, %u to %u: %u events, the stock commit's %d", top, from, to, Soc.Evs, n);
                if (!same) {
                    for (unsigned i = 0; i < Soc.Evs && i < 16; i++)
                        printf("  got %d %x %x\n", Soc.Ev[i].Kind, Soc.Ev[i].A, Soc.Ev[i].B);
                    for (int i = 0; i < n && i < 16; i++)
                        printf("  want %d %x %x\n", want[i].Kind, want[i].A, want[i].B);
                }
                CHECK(Soc.Us - us0 == us, "top %u, %u to %u: waited %llu us, the stock settle times %llu", top, from,
                      to, Soc.Us - us0, us);
                for (int i = 0; i < n; i++)
                    steps += want[i].Kind == EV_SEL;
                if (from != to) {
                    int e = LastStep(MT_STEP_OPP);
                    CHECK(e >= 0 && Soc.StepStatus[e] == STATUS_SUCCESS, "top %u, %u to %u: no record", top, from,
                          to);
                }
                /* The next use comes back at the row, the rails left at it
                 * and the PMIC not asked; and so does the next start. */
                if (((from * 7 + to) & 15) == 0) {
                    unsigned pmic = Soc.PmicOps;

                    CHECK(MtPowerOff(&Q, TRUE) == STATUS_SUCCESS && Q.Rails && Q.RailsRow == to &&
                              SocOnSet() == SOC_RAILS,
                          "top %u, %u to %u: off, rails kept", top, from, to);
                    CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOnAt(to) && Soc.PmicOps == pmic &&
                              Soc.Violations == 0,
                          "top %u, %u to %u: on from the kept rails: %s", top, from, to, Soc.FirstViolation);
                    CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS && SocAllOff(), "top %u, %u to %u: off", top, from, to);
                    CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOnAt(to) && Soc.Violations == 0,
                          "top %u, %u to %u: on again at the row: %s", top, from, to, Soc.FirstViolation);
                }
            }
    }
    printf("dvfs: %d changes in the stock order, %d selector writes\n", pairs, steps);

    /* Refused, nothing touched. */
    {
        static const struct { ULONG Target, Top; NTSTATUS St; } bad[] = {
            { 6, MT_OPP_TOP, STATUS_INVALID_PARAMETER },
            { MT_OPP_COUNT, MT_OPP_TOP, STATUS_INVALID_PARAMETER },
            { 20, MT_OPP_COUNT, STATUS_INVALID_PARAMETER },
        };
        for (unsigned i = 0; i < ARRAYSIZE(bad); i++) {
            unsigned calls;
            (void)Up(MT_OPP_FIXED);
            calls = Soc.Calls;
            CHECK(MtPowerSetOpp(&Q, bad[i].Target, bad[i].Top) == bad[i].St && Soc.Calls == calls &&
                      Q.Opp == MT_OPP_FIXED && !Q.OppFault && LastStep(MT_STEP_OPP_REFUSED) >= 0,
                  "refusal %u", i);
        }
        (void)Up(MT_OPP_FIXED);
        Q.Io.Hop = NULL;
        {
            unsigned calls = Soc.Calls;
            CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_NOT_SUPPORTED && Soc.Calls == calls &&
                      SocAllOnAt(MT_OPP_FIXED),
                  "no hop: refused");
        }
        Q.Uncertain = TRUE;
        CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_INVALID_DEVICE_STATE, "uncertain: refused");
        Q.Uncertain = FALSE;
        /* Off: kept for the next power-on, hop or not. */
        CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS, "off");
        {
            unsigned calls = Soc.Calls;
            CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_SUCCESS && Soc.Calls == calls && Q.OppKept &&
                      Q.Opp == 20,
                  "off: kept");
        }
        CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOnAt(20) && Soc.Violations == 0, "on at the kept row: %s",
              Soc.FirstViolation);
        /* The rails kept at one row and another asked for meanwhile: they
         * are turned off and on again at that one. */
        CHECK(MtPowerOff(&Q, TRUE) == STATUS_SUCCESS && Q.Rails && Q.RailsRow == 20 &&
                  MtPowerSetOpp(&Q, 30, MT_OPP_TOP) == STATUS_SUCCESS && Soc.Evs == 0,
              "rails kept at row 20, then row 30");
        CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && LastStep(MT_STEP_CLEAR) >= 0 && SocAllOnAt(30) && !Q.Rails &&
                  Soc.Violations == 0,
              "on at row 30: %s", Soc.FirstViolation);
        CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_NOT_SUPPORTED && !Q.OppFault, "still no hop");
        CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS && MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_SUCCESS &&
                  MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOnAt(20) && Soc.Violations == 0,
              "back at row 20: %s", Soc.FirstViolation);
        {
            int e = LastStep(MT_STEP_ON_DONE);
            CHECK(e >= 0 && Q.Hz == MtPllHz(Con1(20)), "ON_DONE at the kept row");
        }
        /* Same row: nothing. */
        Q.Io.Hop = NULL;
        SocIo(&Q.Io);
        {
            unsigned calls = Soc.Calls;
            CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_SUCCESS && Soc.Calls == calls, "same row");
        }
    }

    /* The hardware not where this driver left it: nothing written. */
    (void)Up(MT_OPP_FIXED);
    Soc.Sel[0] = (USHORT)((Soc.Sel[0] & ~0x7Fu) | Sel(MtOpp[30].VgpuUv));
    CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_DEVICE_HARDWARE_ERROR && Soc.Evs == 0 && Q.OppFault &&
              Q.OppPart == MT_OPP_PART_STATE,
          "state: part %u, %u events", Q.OppPart, Soc.Evs);
    (void)Up(MT_OPP_FIXED);
    Soc.Pll1 = Con1(30);
    CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_DEVICE_HARDWARE_ERROR && Soc.Evs == 0 &&
              Q.OppPart == MT_OPP_PART_STATE,
          "state: PLL elsewhere");

    /* A start that fails at a kept row: the next is at the fixed point. */
    SocReset(SOC_COLD);
    memset(&Q, 0, sizeof(Q));
    SocIo(&Q.Io);
    Q.Opp = 20;
    Q.OppKept = TRUE;
    Soc.Stuck = STUCK_MUX;
    CHECK(!NT_SUCCESS(MtPowerOn(&Q)) && !Q.OppKept && Q.Opp == MT_OPP_FIXED && SocAllOff(), "failed start at row 20");
    Soc.Stuck = STUCK_NONE;
    CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOn() && Soc.Violations == 0, "then at the fixed point: %s",
          Soc.FirstViolation);
}

/* ---- failures ---- */

void TestOppFailures(void)
{
    static const struct { ULONG Top, From, To; } t[] = {
        { 0, 44, 0 }, { 0, 0, 44 }, { 7, 44, 7 }, { 7, 7, 44 }, { 7, 11, 10 }, { 7, 10, 11 }, { 7, 20, 25 },
        { 7, 25, 20 }, { 7, 33, 32 }, { 0, 44, 35 }, { 0, 35, 44 }, { 7, 12, 9 }, { 0, 3, 1 },
    };
    int runs = 0;

    for (unsigned i = 0; i < ARRAYSIZE(t); i++) {
        unsigned total, c0;

        (void)Up(t[i].From);
        c0 = Soc.Calls;
        (void)MtPowerSetOpp(&Q, t[i].To, t[i].Top);
        total = Soc.Calls - c0;
        CHECK(total > 3, "%u to %u: %u accesses", t[i].From, t[i].To, total);
        for (int applies = 0; applies < 2; applies++)
            for (unsigned k = 1; k <= total; k++) {
                NTSTATUS st;
                ULONG pcw;
                int e;

                (void)Up(t[i].From);
                Soc.FailAt = Soc.Calls + k;
                Soc.FailApplies = applies;
                Soc.FailStatus = Errs[k % ARRAYSIZE(Errs)];
                st = MtPowerSetOpp(&Q, t[i].To, t[i].Top);
                runs++;
                CHECK(!NT_SUCCESS(st) && Q.OppFault && !Q.OppKept && Q.On && Q.OppPart != MT_OPP_PART_NONE,
                      "%u to %u, access %u%s: 0x%x part %u", t[i].From, t[i].To, k, applies ? " (applied)" : "", st,
                      Q.OppPart);
                CHECK(Soc.Violations == 0, "%u to %u, access %u%s: %s", t[i].From, t[i].To, k,
                      applies ? " (applied)" : "", Soc.FirstViolation);
                /* The clock is one of the two rows', the rails hold what it needs. */
                pcw = Soc.Pll1 & 0x3FFFFFu;
                CHECK(pcw == (Con1(t[i].From) & 0x3FFFFFu) || pcw == (Con1(t[i].To) & 0x3FFFFFu),
                      "%u to %u, access %u: PCW 0x%x", t[i].From, t[i].To, k, pcw);
                e = LastStep(MT_STEP_OPP);
                CHECK(e >= 0 && Soc.StepStatus[e] == st, "%u to %u, access %u: not recorded", t[i].From, t[i].To, k);
                /* No change after, the stop and the next start at the fixed point. */
                Soc.FailAt = 0;
                Soc.FailApplies = 0;
                {
                    unsigned calls = Soc.Calls;
                    CHECK(MtPowerSetOpp(&Q, MT_OPP_FIXED, t[i].Top) == STATUS_INVALID_DEVICE_STATE &&
                              Soc.Calls == calls,
                          "%u to %u, access %u: a change after a failure", t[i].From, t[i].To, k);
                }
                CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS && SocAllOff() && Soc.Violations == 0,
                      "%u to %u, access %u: off 0x%x %s", t[i].From, t[i].To, k, SocOnSet(), Soc.FirstViolation);
                Q.OppFault = FALSE;     /* the next start's DVFS (MtHostAttach) */
                CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOn() && Soc.Violations == 0,
                      "%u to %u, access %u: next start not at the fixed point", t[i].From, t[i].To, k);
            }
    }
    printf("dvfs: %d single-failure runs, each left safe\n", runs);

    /* The hop says done and the PCW stays. */
    (void)Up(MT_OPP_FIXED);
    Soc.Stuck = STUCK_HOP;
    CHECK(MtPowerSetOpp(&Q, 20, MT_OPP_TOP) == STATUS_DEVICE_HARDWARE_ERROR && Q.OppPart == MT_OPP_PART_RATE &&
              Soc.Violations == 0 && SocRailsRow() == 20,
          "stuck hop: part %u", Q.OppPart);
    Soc.Stuck = STUCK_NONE;
    (void)Up(10);
    Soc.Stuck = STUCK_HOP;
    CHECK(MtPowerSetOpp(&Q, 30, MT_OPP_TOP) == STATUS_DEVICE_HARDWARE_ERROR && Soc.Violations == 0 &&
              SocRailsRow() == 10 && Q.Opp == 10,
          "stuck hop going down: the rails stay up");
    /* VSRAM_GPU's readback one step off. */
    (void)Up(MT_OPP_FIXED);
    Soc.Stuck = STUCK_DA;
    Soc.StuckArg = 1;
    {
        unsigned long long us0 = Soc.Us;
        CHECK(MtPowerSetOpp(&Q, 10, MT_OPP_TOP) == STATUS_IO_TIMEOUT && Q.OppPart == MT_OPP_PART_VOLT &&
                  Soc.Violations == 0 && (Soc.Pll1 & 0x3FFFFFu) == 0x0F0000 && Soc.Us - us0 < 2000,
              "stuck readback: part %u, %llu us", Q.OppPart, Soc.Us - us0);
    }
    Soc.Stuck = STUCK_NONE;
}

/* ---- the DVFS layer ---- */

static MT_DVFS D;

static void DvfsUp(ULONG Asked, ULONG Row)
{
    (void)Up(Row);
    MtDvfsStart(&D, &Q, Asked, MT_OPP_TOP, 0, STATUS_SUCCESS);
}

/* The governor and the changes, as the Windows side runs them: a sample,
 * then the change the governor asks for. */
static void Run(ULONG Ticks, ULONG Util, ULONG *Seen)
{
    for (ULONG i = 0; i < Ticks; i++) {
        ULONG cur = D.Mode == MT_DVFS_SHADOW ? D.Shadow : Q.Opp;
        ULONG next = MtDvfsTick(&D, cur, (ULONG64)MT_GOV_PERIOD_US * Util / 100, MT_GOV_PERIOD_US);
        if (next != cur)
            CHECK(MtDvfsSetOpp(&D, &Q, next) == STATUS_SUCCESS, "tick %u: %u to %u", i, cur, next);
        if (Seen != NULL)
            Seen[Q.Opp] = 1;
    }
}

void TestDvfs(void)
{
    ULONG seen[MT_OPP_COUNT];
    unsigned calls, n;
    int e;

    /* The switch. */
    DvfsUp(MT_DVFS_ON, MT_OPP_FIXED);
    e = LastStep(MT_STEP_DVFS_START);
    CHECK(D.Mode == MT_DVFS_ON && D.Top == MT_OPP_TOP && D.Cap == MT_OPP_TOP && e >= 0, "on");
    Q.Io.Hop = NULL;
    MtDvfsStart(&D, &Q, MT_DVFS_ON, MT_OPP_TOP, 0, STATUS_SUCCESS);
    CHECK(D.Mode == MT_DVFS_SHADOW, "on without a hop: shadow");
    MtDvfsStart(&D, &Q, MT_DVFS_SHADOW, 99, 0, STATUS_SUCCESS);
    CHECK(D.Mode == MT_DVFS_SHADOW && D.Top == MT_OPP_TOP, "shadow, top out of the table");
    MtDvfsStart(&D, &Q, MT_DVFS_OFF, MT_OPP_TOP, 0, STATUS_SUCCESS);
    CHECK(D.Mode == MT_DVFS_OFF, "off");
    MtDvfsStart(&D, &Q, 5, MT_OPP_TOP, 0, STATUS_SUCCESS);
    CHECK(D.Mode == MT_DVFS_OFF, "an unknown value: off");

    /* Off: refused, and only the first refusals recorded. */
    n = CountStep(MT_STEP_OPP_REFUSED);
    calls = Soc.Calls;
    for (int i = 0; i < 6; i++)
        CHECK(MtDvfsSetOpp(&D, &Q, 20) == STATUS_NOT_SUPPORTED, "off: set_opp");
    CHECK(Soc.Calls == calls && D.Refused == 6 && CountStep(MT_STEP_OPP_REFUSED) - n == MT_DVFS_REFUSED_FIRST &&
              Q.Opp == MT_OPP_FIXED,
          "off: %u refusals recorded", CountStep(MT_STEP_OPP_REFUSED) - n);
    CHECK(MtDvfsCap(&D, &Q, 30) == STATUS_SUCCESS && Soc.Calls == calls && LastStep(MT_STEP_OPP_CAP) >= 0,
          "off: the cap recorded, nothing changed");

    /* On: set_opp, refused outside the table, the cap. */
    DvfsUp(MT_DVFS_ON, MT_OPP_FIXED);
    CHECK(MtDvfsSetOpp(&D, &Q, 6) == STATUS_INVALID_PARAMETER && Q.Opp == MT_OPP_FIXED, "above the top");
    CHECK(MtDvfsSetOpp(&D, &Q, 20) == STATUS_SUCCESS && SocAllOnAt(20) && MtDvfsCurrent(&D, &Q) == 20, "to 20");
    CHECK(MtDvfsCap(&D, &Q, 50) == STATUS_SUCCESS && D.Cap == 23 && SocAllOnAt(23) && Soc.Violations == 0,
          "cap 50%%: row %u", Q.Opp);
    e = LastStep(MT_STEP_OPP_CAP);
    CHECK(e >= 0, "cap recorded");
    CHECK(MtDvfsSetOpp(&D, &Q, 10) == STATUS_SUCCESS && SocAllOnAt(23), "capped set_opp");
    CHECK(MtDvfsCap(&D, &Q, 100) == STATUS_SUCCESS && D.Cap == MT_OPP_TOP && SocAllOnAt(23), "cap lifted: no change");
    CHECK(MtDvfsSetOpp(&D, &Q, 10) == STATUS_SUCCESS && SocAllOnAt(10), "uncapped set_opp");
    CHECK(MtDvfsCap(&D, &Q, 0) == STATUS_SUCCESS && SocAllOnAt(MT_OPP_FIXED), "cap 0%%: the slowest row");
    /* The cap with the GPU off: the row the next start takes. */
    CHECK(MtDvfsCap(&D, &Q, 100) == STATUS_SUCCESS && MtDvfsSetOpp(&D, &Q, 15) == STATUS_SUCCESS, "to 15");
    CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS, "off");
    calls = Soc.Calls;
    CHECK(MtDvfsCap(&D, &Q, 50) == STATUS_SUCCESS && Soc.Calls == calls && Q.Opp == 23 && Q.OppKept,
          "cap while off");
    CHECK(MtPowerOn(&Q) == STATUS_SUCCESS && SocAllOnAt(23) && Soc.Violations == 0, "on at the capped row");

    /* Shadow: decided and noted, nothing touched. */
    DvfsUp(MT_DVFS_SHADOW, MT_OPP_FIXED);
    calls = Soc.Calls;
    CHECK(MtDvfsSetOpp(&D, &Q, 20) == STATUS_SUCCESS && D.Shadow == 20 && Q.Opp == MT_OPP_FIXED &&
              Soc.Calls == calls,
          "shadow set_opp");
    e = LastStep(MT_STEP_OPP);
    CHECK(e >= 0, "shadow change recorded");
    Run(40, 100, NULL);
    CHECK(D.Shadow == MT_OPP_TOP && Q.Opp == MT_OPP_FIXED && Soc.Calls == calls && SocAllOn(), "shadow under load");

    /* The governor driving the changes: full load to the top in steps of
     * three, idle back to the bottom one row at a time. */
    DvfsUp(MT_DVFS_ON, MT_OPP_FIXED);
    memset(seen, 0, sizeof(seen));
    Run(13, 100, NULL);
    CHECK(Q.Opp == MT_OPP_FIXED - 3 * 12 - 1 || Q.Opp == MT_OPP_TOP, "full load: row %u after 13 samples", Q.Opp);
    Run(10, 100, NULL);
    CHECK(Q.Opp == MT_OPP_TOP && SocAllOnAt(MT_OPP_TOP) && Soc.Violations == 0, "full load: at the top (%u)", Q.Opp);
    Run(60, 0, seen);
    n = 0;
    for (ULONG i = MT_OPP_TOP; i < MT_OPP_COUNT; i++)
        n += seen[i];
    CHECK(Q.Opp == MT_OPP_FIXED && SocAllOn() && n == MT_OPP_COUNT - MT_OPP_TOP && Soc.Violations == 0,
          "idle: down through every row (%u seen), at %u", n, Q.Opp);
    CHECK(D.Changes > MT_DVFS_REC_FIRST && D.Written == MT_DVFS_REC_FIRST &&
              CountStep(MT_STEP_OPP) == MT_DVFS_REC_FIRST,
          "records: %u changes, %u written, %u entries", D.Changes, D.Written, CountStep(MT_STEP_OPP));
    /* Under a cap the governor stops at the ceiling. */
    CHECK(MtDvfsCap(&D, &Q, 50) == STATUS_SUCCESS, "cap 50%%");
    Run(30, 100, NULL);
    CHECK(Q.Opp == 23 && SocAllOnAt(23), "under the cap: row %u", Q.Opp);
    /* Half load settles between the thresholds. */
    CHECK(MtDvfsCap(&D, &Q, 100) == STATUS_SUCCESS, "cap off");
    Run(100, 60, NULL);
    {
        ULONG at = Q.Opp;
        Run(20, 69, NULL);
        CHECK(Q.Opp == at && Soc.Violations == 0, "69%% holds row %u (now %u)", at, Q.Opp);
    }

    /* A failed change: recorded although quiet, DVFS off, the next start
     * at the fixed point. */
    n = CountStep(MT_STEP_OPP);
    Soc.FailAt = Soc.Calls + 3;
    Soc.FailStatus = STATUS_IO_TIMEOUT;
    CHECK(!NT_SUCCESS(MtDvfsSetOpp(&D, &Q, MT_OPP_TOP)) && D.Mode == MT_DVFS_OFF && D.Failed == 1 &&
              CountStep(MT_STEP_OPP) == n + 1 && Soc.Violations == 0,
          "a failure: mode %u", D.Mode);
    Soc.FailAt = 0;
    CHECK(MtDvfsSetOpp(&D, &Q, 20) == STATUS_NOT_SUPPORTED, "no change after it");
    CHECK(MtDvfsTick(&D, Q.Opp, 2000, 2000) == Q.Opp, "the governor stops");

    /* The summary: once a minute at most, and at the end. */
    DvfsUp(MT_DVFS_ON, MT_OPP_FIXED);
    n = CountStep(MT_STEP_OPP_SUMMARY);
    MtDvfsSummary(&D, &Q, 1000, FALSE);
    Run(20, 100, NULL);
    MtDvfsSummary(&D, &Q, 30000, FALSE);
    CHECK(CountStep(MT_STEP_OPP_SUMMARY) == n, "summary before a minute");
    MtDvfsSummary(&D, &Q, 61000, FALSE);
    e = LastStep(MT_STEP_OPP_SUMMARY);
    CHECK(CountStep(MT_STEP_OPP_SUMMARY) == n + 1 && e >= 0, "summary after a minute");
    MtDvfsSummary(&D, &Q, 70000, FALSE);
    CHECK(CountStep(MT_STEP_OPP_SUMMARY) == n + 1, "nothing new: no summary");
    Run(5, 0, NULL);
    MtDvfsSummary(&D, &Q, 80000, TRUE);
    MtDvfsStop(&D, &Q);
    CHECK(CountStep(MT_STEP_OPP_SUMMARY) == n + 2 && LastStep(MT_STEP_DVFS_STOP) >= 0, "summary and stop at the end");
}

/* ---- the record ---- */

static unsigned char Dr[MT_REC_BYTES];

/* A maliwddm start with DVFS: the switch, the governor's changes, a cap,
 * a minute's summary, a change that fails, the stop. */
void TestDvfsFile(const char *Path)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Dr;
    FILE *f;

    memset(Dr, 0, sizeof(Dr));
    MtRecAdopt(Dr, 0);
    SocReset(SOC_COLD);
    memset(&Q, 0, sizeof(Q));
    SocIo(&Q.Io);
    SocRing = Dr;
    SocRingWriter = 'W';
    SocRingT0 = 7400;
    MtRecAppend(Dr, 'W', MT_STEP_START, STATUS_SUCCESS, 7400, 14, 0, 0, 0);
    Q.Opp = MT_OPP_FIXED;
    CHECK(MtPowerOn(&Q) == STATUS_SUCCESS, "record: on");
    MtRecAppend(Dr, 'W', MT_STEP_START_DONE, STATUS_SUCCESS, 7400, 1, 3, 1, 1);
    {
        ULONG src, top;
        NTSTATUS why;

        DvMake(220, 0x01);
        top = TopFrom(STATUS_SUCCESS, sizeof(Dv), ~0u, &src, &why);
        MtDvfsStart(&D, &Q, MT_DVFS_ON, top, src, why);
    }
    MtDvfsSummary(&D, &Q, 7400, FALSE);
    Run(6, 100, NULL);
    CHECK(MtDvfsCap(&D, &Q, 36) == STATUS_SUCCESS && Q.Opp == 29, "record: cap");
    Run(4, 0, NULL);
    MtDvfsSummary(&D, &Q, 7400 + 61000, FALSE);
    Soc.Stuck = STUCK_HOP;
    CHECK(MtDvfsSetOpp(&D, &Q, 29) == STATUS_DEVICE_HARDWARE_ERROR, "record: a failed change");
    Soc.Stuck = STUCK_NONE;
    CHECK(MtDvfsSetOpp(&D, &Q, 30) == STATUS_NOT_SUPPORTED, "record: refused after it");
    MtDvfsSummary(&D, &Q, 7400 + 62000, TRUE);
    MtDvfsStop(&D, &Q);
    CHECK(MtPowerOff(&Q, FALSE) == STATUS_SUCCESS && SocAllOff() && Soc.Violations == 0, "record: off at row %u", Q.Opp);
    MtRecAppend(Dr, 'W', MT_STEP_STOP, STATUS_SUCCESS, 7400 + 62000, 5210, 1, 0, 0);
    SocRing = NULL;
    f = fopen(Path, "wb");
    CHECK(f != NULL && fwrite(Dr, 1, sizeof(Dr), f) == sizeof(Dr) && fclose(f) == 0, "record: writing %s", Path);
    printf("dvfs record: %d entries in %s\n", (int)h->Next, Path);
}
