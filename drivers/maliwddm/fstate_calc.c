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
    return Component < FS_COMPONENTS && F < FS_STATES ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static void Rec(FS *S, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    if (S->Io.Rec != NULL)
        S->Io.Rec(S->Io.Ctx, Step, St, A, B, C, D);
}

static void Quiet(FS *S, BOOLEAN On)
{
    if (S->Io.Quiet != NULL)
        S->Io.Quiet(S->Io.Ctx, On);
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

/* The first transitions of a start, every D-state change and everything
 * after a failure go into the record step by step, as a start does; the
 * others only as their own entry at counts 1, 2, 4, 8 and so on, and
 * whenever something fails. */
static BOOLEAN Detail(const FS *S, ULONG Count, ULONG Why)
{
    return S->DetailAll || Count <= FS_DETAIL || Why == FS_WHY_D3 || Why == FS_WHY_D0 || S->OffFails != 0 ||
           S->OnFails != 0;
}

void FsStart(FS *S, const FS_IO *Io, BOOLEAN On, BOOLEAN DetailAll)
{
    RtlZeroMemory(S, sizeof(*S));
    S->Io = *Io;
    S->On = On;
    S->Held = !On;
    S->D0 = TRUE;
    S->DetailAll = DetailAll;
}

/* The GPU off. Force (D3): without asking whether anything of the GPU's is
 * in flight. FALSE: put back, nothing changed. */
static BOOLEAN Off(FS *S, ULONG Why, BOOLEAN Force)
{
    ULONG running = 0, queued = 0, n = S->Offs + 1;
    BOOLEAN detail = Detail(S, n, Why);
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
    if (!detail)
        Quiet(S, TRUE);
    Rec(S, MT_STEP_RPM_OFF | MT_STEP_BEGIN, STATUS_PENDING, Why, n, 0, 0);
    /* As the stop and D3 always did: the power domains go even if a core
     * did not report off. */
    first = S->Io.CoresOff(S->Io.Ctx);
    S->On = FALSE;
    st = S->Io.PowerOff(S->Io.Ctx);
    if (NT_SUCCESS(first))
        first = st;
    if (!detail)
        Quiet(S, FALSE);
    S->Offs = n;
    S->LastOffUs = Us(t0, Now(S));
    if (S->LastOffUs > S->MaxOffUs)
        S->MaxOffUs = S->LastOffUs;
    if (!NT_SUCCESS(first))
        S->OffFails++;
    if (detail || Pow2(n) || !NT_SUCCESS(first))
        Rec(S, MT_STEP_RPM_OFF, first, Why, n, S->LastOffUs, S->MaxOffUs);
    return TRUE;
}

/* The GPU on. AskedUs: when the F0 it answers was asked for, 0 for none. */
static void On(FS *S, ULONG Why, ULONG64 AskedUs)
{
    ULONG n = S->Ons + 1, failed = FS_ON_OK, total;
    BOOLEAN detail = Detail(S, n, Why);
    ULONG64 t0 = Now(S), t1;
    NTSTATUS st;

    if (!detail)
        Quiet(S, TRUE);
    Rec(S, MT_STEP_RPM_ON | MT_STEP_BEGIN, STATUS_PENDING, Why, n, 0, 0);
    st = S->Io.PowerOn(S->Io.Ctx);
    if (!NT_SUCCESS(st)) {
        failed = FS_ON_POWER;   /* MtPowerOn took down what it had brought up */
    } else {
        st = S->Io.Init(S->Io.Ctx);
        if (!NT_SUCCESS(st)) {
            failed = FS_ON_INIT;
            (void)S->Io.CoresOff(S->Io.Ctx);
            (void)S->Io.PowerOff(S->Io.Ctx);
        }
    }
    if (!detail)
        Quiet(S, FALSE);
    t1 = Now(S);
    S->Ons = n;
    S->On = failed == FS_ON_OK;
    if (failed != FS_ON_OK) {
        S->OnFails++;
        S->Io.Lose(S->Io.Ctx);
    }
    S->Held = FALSE;
    S->Io.Release(S->Io.Ctx, failed != FS_ON_OK);
    S->LastOnUs = Us(t0, t1);
    /* What dxgkrnl waited for: from its request when there was one. */
    total = AskedUs != 0 && AskedUs <= t0 ? Us(AskedUs, t1) : S->LastOnUs;
    if (failed == FS_ON_OK && total > S->MaxOnUs)
        S->MaxOnUs = total;
    if (detail || Pow2(n) || failed != FS_ON_OK)
        Rec(S, MT_STEP_RPM_ON, st, Why | failed << 8, n, S->LastOnUs, total);
    if (failed == FS_ON_OK && Why == FS_WHY_F0 && total > FS_F1_LATENCY_US) {
        S->Slow++;
        if (Pow2(S->Slow))
            Rec(S, MT_STEP_RPM_SLOW, STATUS_SUCCESS, total, FS_F1_LATENCY_US, S->Slow, n);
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
        else if (S->D0 && !S->On && S->Io.Up(S->Io.Ctx))
            On(S, FS_WHY_F0, AskedUs);
        /* F0 in D3 waits for D0, which powers on in F0. */
        if (Detail(S, n, 0) || Pow2(n))
            Rec(S, MT_STEP_RPM_F, STATUS_SUCCESS, FS_GPU | from << 8 | Want << 16, wasOn | S->On << 1, n,
                Us(AskedUs, Now(S)));
        *Complete = TRUE;
    }
    /* Nothing left waiting (a preemption or a reset took it): no power-on.
     * A submission after this look asks again. */
    if (Wake && S->D0 && !S->On && S->Io.Up(S->Io.Ctx) && S->Io.Waiting(S->Io.Ctx)) {
        S->Wakes++;
        if (Pow2(S->Wakes))
            Rec(S, MT_STEP_RPM_WAKE, STATUS_SUCCESS, S->F, S->Wakes, S->Requests, 0);
        On(S, FS_WHY_SUBMIT, 0);
        /* In F1 the GPU goes off again a hold-off after the work. */
        S->IdleSince = Now(S);
    }
    return Idle(S);
}

void FsDstate(FS *S, BOOLEAN D0)
{
    if (!D0) {
        S->D0 = FALSE;
        if (S->On)
            (void)Off(S, FS_WHY_D3, TRUE);
        return;
    }
    S->D0 = TRUE;
    if (!S->On && (S->F == 0 || S->Io.Waiting(S->Io.Ctx)) && S->Io.Up(S->Io.Ctx))
        On(S, FS_WHY_D0, 0);
    /* In F1 it stays off; the hold-off starts again for one left on. */
    S->IdleSince = Now(S);
}

void FsStop(FS *S, BOOLEAN Asked, ULONG Want, ULONG Quieted, BOOLEAN *Complete)
{
    *Complete = Asked;
    if (Asked)
        S->F = Want;
    Rec(S, MT_STEP_RPM_STOP, STATUS_SUCCESS, S->Offs, S->Ons, S->MaxOnUs, Quieted);
}
