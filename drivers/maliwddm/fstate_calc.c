// SPDX-License-Identifier: GPL-2.0
/*
 * The GPU's runtime power (fstate_calc.h). docs/MT6789-RUNTIME-POWER.md
 * gives the source of each number.
 */
#define MT6789_NO_HOST
#include "fstate_calc.h"

#define US_TO_100NS             10ull
#define MS_TO_100NS             10000ull

NTSTATUS FsDescribe(ULONG Component, FS_DESC *D)
{
    if (Component >= FS_COMPONENTS || D == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(D, sizeof(*D));
    if (Component == FS_PANEL) {
        /* A lit video-mode panel still needs scan-out while the engine
         * sleeps. Its D-state, including the backlight, belongs to the
         * existing child SetPowerState path. No parallel F1 sequence. */
        D->States = 1;
        D->PowerUw[0] = FS_PANEL_POWER_UW;
        D->Name = FS_PANEL_NAME;
        return STATUS_SUCCESS;
    }
    D->States = FS_STATES;
    D->PowerUw[0] = FS_F0_POWER_UW;
    D->Latency[1] = FS_F1_LATENCY_US * US_TO_100NS;
    D->Residency[1] = FS_F1_RESIDENCY_MS * MS_TO_100NS;
    D->PowerUw[1] = 0;
    D->Node = 0;
    D->Name = FS_NAME;
    return STATUS_SUCCESS;
}

NTSTATUS FsCheck(ULONG Component, ULONG F)
{
    if (Component == FS_PANEL)
        return F == 0 ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    return Component == FS_GPU && F < FS_STATES ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static void Rec(FS *S, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    if (S->Io.Rec != NULL)
        S->Io.Rec(S->Io.Ctx, Step, St, A, B, C, D);
}

static void Quiet(FS *S, ULONG Level)
{
    if (S->Io.Quiet != NULL)
        S->Io.Quiet(S->Io.Ctx, Level);
}

static ULONG64 Now(FS *S)
{
    return S->Io.NowUs(S->Io.Ctx);
}

static ULONG Us(ULONG64 From, ULONG64 To)
{
    ULONG64 d = To > From ? To - From : 0;
    return d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (ULONG)d;
}

static BOOLEAN Pow2(ULONG N)
{
    return N != 0 && (N & (N - 1)) == 0;
}

/* The first transitions of a start and the next after a first failure go into
 * the record step by step, as a start does, those with the D-state counted
 * apart. Of the others it takes only what fails, and nothing when the same
 * has just failed: a GPU that stays away is asked for at every F0. A
 * transition's own entry goes in at counts 1, 2, 4, 8 and so on. */
static void DetailNext(FS *S)
{
    S->Full[0] = S->Full[1] = 2 * FS_DETAIL;    /* offs and ons */
}

static ULONG Level(FS *S, ULONG Why, ULONG Row)
{
    ULONG *full = &S->Full[Why == FS_WHY_D3 || Why == FS_WHY_D0];

    if (*full != 0) {
        --*full;
        return FS_REC_ALL;
    }
    return S->DetailAll ? FS_REC_ALL : Row != 0 ? FS_REC_NONE : FS_REC_FAILED;
}

void FsStart(FS *S, const FS_IO *Io, BOOLEAN On, BOOLEAN DetailAll)
{
    RtlZeroMemory(S, sizeof(*S));
    S->Io = *Io;
    S->On = On;
    S->Held = !On;
    S->D0 = TRUE;
    S->DetailAll = DetailAll;
    DetailNext(S);
}

/* The GPU off, or in D3 the rails of one already off. Force: without asking
 * whether anything of the GPU's is in flight. FALSE: put back, nothing
 * changed. */
static BOOLEAN Off(FS *S, ULONG Why, BOOLEAN Force)
{
    ULONG running = 0, queued = 0, n = S->Offs + 1, level;
    ULONG64 t0 = Now(S);
    NTSTATUS first, st;

    /* Not ready and held first: nothing after this reads the GPU's
     * registers, starts a chain on it or brings it up after a reset. */
    if (!S->Io.Quiesce(S->Io.Ctx, Force, &running, &queued)) {
        S->Busy++;
        if (Pow2(S->Busy))
            Rec(S, MT_STEP_RPM_BUSY, STATUS_DEVICE_BUSY, running, queued, S->Busy, Why);
        return FALSE;
    }
    S->Held = TRUE;
    level = Level(S, Why, S->OffRow);
    if (level != FS_REC_ALL)
        Quiet(S, level);
    Rec(S, MT_STEP_RPM_OFF | MT_STEP_BEGIN, STATUS_PENDING, Why, n, 0, 0);
    /* As the stop and D3 always did: the power domains go even if a core
     * did not report off. */
    first = S->On ? S->Io.CoresOff(S->Io.Ctx) : STATUS_SUCCESS;
    S->On = FALSE;
    st = S->Io.PowerOff(S->Io.Ctx, Why == FS_WHY_F1);
    if (NT_SUCCESS(first))
        first = st;
    if (level != FS_REC_ALL)
        Quiet(S, FS_REC_ALL);
    S->Offs = n;
    S->LastOffUs = Us(t0, Now(S));
    if (S->LastOffUs > S->MaxOffUs)
        S->MaxOffUs = S->LastOffUs;
    if (NT_SUCCESS(first)) {
        S->OffRow = 0;
    } else {
        S->OffFails++;
        if (S->OffRow++ == 0)
            DetailNext(S);
    }
    if (level == FS_REC_ALL || Pow2(n) || Pow2(S->OffRow))
        Rec(S, MT_STEP_RPM_OFF, first, Why, n, S->LastOffUs, S->MaxOffUs);
    return TRUE;
}

/* The GPU on. AskedUs: when the F0 it answers was asked for, 0 for none. */
static void On(FS *S, ULONG Why, ULONG64 AskedUs)
{
    ULONG n = S->Ons + 1, failed = FS_ON_OK, total, running, queued, level = Level(S, Why, S->OnRow);
    BOOLEAN lost = FALSE;
    ULONG64 t0 = Now(S), t1;
    NTSTATUS st;

    if (level != FS_REC_ALL)
        Quiet(S, level);
    Rec(S, MT_STEP_RPM_ON | MT_STEP_BEGIN, STATUS_PENDING, Why, n, 0, 0);
    /* Let go when the last try failed: from here on what comes waits. */
    if (!S->Held)
        S->Held = S->Io.Quiesce(S->Io.Ctx, TRUE, &running, &queued);
    st = S->Io.PowerOn(S->Io.Ctx);
    if (!NT_SUCCESS(st)) {
        failed = FS_ON_POWER;   /* MtPowerOn took down what it had brought up */
    } else {
        st = S->Io.Init(S->Io.Ctx);
        if (!NT_SUCCESS(st)) {
            failed = FS_ON_INIT;
            (void)S->Io.CoresOff(S->Io.Ctx);
            (void)S->Io.PowerOff(S->Io.Ctx, FALSE);
        }
    }
    if (level != FS_REC_ALL)
        Quiet(S, FS_REC_ALL);
    t1 = Now(S);
    S->Ons = n;
    S->On = failed == FS_ON_OK;
    if (S->On) {
        S->OnRow = 0;
    } else {
        ULONG resets = S->Io.Resets(S->Io.Ctx);

        S->OnFails++;
        if (S->OnRow++ == 0) {
            S->FailResets = resets;
            DetailNext(S);
        }
        lost = resets != S->FailResets || !S->Io.Up(S->Io.Ctx);
    }
    if (S->On || lost) {
        S->Held = FALSE;
        S->Io.Release(S->Io.Ctx, lost);
    }
    S->LastOnUs = Us(t0, t1);
    /* What dxgkrnl waited for: from its request when there was one. */
    total = AskedUs != 0 && AskedUs <= t0 ? Us(AskedUs, t1) : S->LastOnUs;
    if (failed == FS_ON_OK && total > S->MaxOnUs)
        S->MaxOnUs = total;
    if (level == FS_REC_ALL || Pow2(n) || Pow2(S->OnRow))
        Rec(S, MT_STEP_RPM_ON, st, Why | failed << 8 | (lost ? FS_ON_LOST : 0), n, S->LastOnUs, total);
    if (failed == FS_ON_OK && Why == FS_WHY_F0 && total > FS_F1_LATENCY_US) {
        S->Slow++;
        if (Pow2(S->Slow))
            Rec(S, MT_STEP_RPM_SLOW, STATUS_SUCCESS, total, FS_F1_LATENCY_US, S->Slow, n);
    }
}

/* The GPU is needed: on, or what waits let go when it cannot be (a reset
 * holds submissions too, without Held). */
static void Need(FS *S, ULONG Why, ULONG64 AskedUs)
{
    if (S->Io.Up(S->Io.Ctx)) {
        On(S, Why, AskedUs);
    } else {
        S->Held = FALSE;
        S->Io.Release(S->Io.Ctx, TRUE);
    }
}

/* With the GPU on in F1: off once the hold-off is over. The ms to wait. */
static ULONG Idle(FS *S)
{
    ULONG ms;

    if (S->F == 0 || !S->On || !S->D0)
        return FS_FOREVER;
    ms = Us(S->IdleSince, Now(S)) / 1000;
    if (ms < FS_HOLDOFF_MS)
        return FS_HOLDOFF_MS - ms;
    return Off(S, FS_WHY_F1, FALSE) ? FS_FOREVER : FS_RETRY_MS;
}

ULONG FsRun(FS *S, BOOLEAN Asked, ULONG Want, ULONG64 AskedUs, BOOLEAN Wake, BOOLEAN *Complete)
{
    *Complete = FALSE;
    if (Asked) {
        ULONG from = S->F, n = ++S->Requests;
        BOOLEAN wasOn = S->On;

        S->F = Want;
        if (Want != 0)
            S->IdleSince = Now(S);
        else if (S->D0 && !S->On)
            Need(S, FS_WHY_F0, AskedUs);
        /* F0 in D3 waits for D0, which powers on in F0. */
        if (S->DetailAll || Pow2(n))
            Rec(S, MT_STEP_RPM_F, STATUS_SUCCESS, FS_GPU | from << 8 | Want << 16, wasOn | S->On << 1, n,
                Us(AskedUs, Now(S)));
        *Complete = TRUE;
    }
    /* Nothing left waiting (a preemption or a reset took it): no power-on.
     * A submission after this look asks again. */
    if (Wake && S->D0 && !S->On && S->Io.Waiting(S->Io.Ctx)) {
        S->Wakes++;
        if (Pow2(S->Wakes))
            Rec(S, MT_STEP_RPM_WAKE, STATUS_SUCCESS, S->F, S->Wakes, S->Requests, 0);
        Need(S, FS_WHY_SUBMIT, 0);
        /* In F1 the GPU goes off again a hold-off after the work. */
        S->IdleSince = Now(S);
    }
    return Idle(S);
}

void FsDstate(FS *S, BOOLEAN D0)
{
    if (!D0) {
        S->D0 = FALSE;
        (void)Off(S, FS_WHY_D3, TRUE);
        return;
    }
    S->D0 = TRUE;
    if (!S->On && (S->F == 0 || S->Io.Waiting(S->Io.Ctx)))
        Need(S, FS_WHY_D0, 0);
    /* In F1 it stays off; the hold-off starts again for one left on. */
    S->IdleSince = Now(S);
}

void FsLost(FS *S)
{
    if (S->On)
        (void)Off(S, FS_WHY_RESET, TRUE);
}

void FsStop(FS *S, BOOLEAN Asked, ULONG Want, ULONG Quieted, BOOLEAN *Complete)
{
    *Complete = Asked;
    if (Asked)
        S->F = Want;
    Rec(S, MT_STEP_RPM_STOP, STATUS_SUCCESS, S->Offs, S->Ons, S->MaxOnUs, Quieted);
}
